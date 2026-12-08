#include <atomic>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <math.h>
#include <sstream>
#include <cassert>
#include <cstdio>
#include <string>

#include "Networking.h"
#include "Log.h"
#include "PlatformUtils.h"
#include "RenderThread.h"

namespace Network
{

static std::atomic<bool> s_PlainHttpAllowed{false};

void AllowPlainHttp(bool _allow) { s_PlainHttpAllowed.store(_allow); }
bool PlainHttpAllowed() { return s_PlainHttpAllowed.load(); }

bool IsWebUrl(std::string_view _url)
{
    constexpr std::string_view kHttps = "https://";
    constexpr std::string_view kHttp = "http://";
    if (_url.size() > kHttps.size() && _url.substr(0, kHttps.size()) == kHttps)
        return true;
    return PlainHttpAllowed() && _url.size() > kHttp.size() &&
           _url.substr(0, kHttp.size()) == kHttp;
}

// Limits a handle, and the redirects it follows, to https (and http where that's allowed).
// libcurl otherwise takes every protocol it was built with: file, ftp, smb and more on
// Windows and with a system libcurl (#1008).
static CURLcode RestrictToWebProtocols(CURL* _pCurl)
{
    const bool http = PlainHttpAllowed();
    CURLcode code = CURLE_UNKNOWN_OPTION;
#if LIBCURL_VERSION_NUM >= 0x075500
    const char* names = http ? "http,https" : "https";
    code = curl_easy_setopt(_pCurl, CURLOPT_PROTOCOLS_STR, names);
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_REDIR_PROTOCOLS_STR, names);
#endif
    if (code != CURLE_UNKNOWN_OPTION)
        return code;
    // A libcurl older than 7.85 at run time (the Mac links the system's): the options it
    // has, which newer headers mark as deprecated.
    const long bits = CURLPROTO_HTTPS | (http ? CURLPROTO_HTTP : 0);
#ifdef CURL_IGNORE_DEPRECATION
    CURL_IGNORE_DEPRECATION(
        code = curl_easy_setopt(_pCurl, CURLOPT_PROTOCOLS, bits);
        if (code == CURLE_OK)
            code = curl_easy_setopt(_pCurl, CURLOPT_REDIR_PROTOCOLS, bits);
    )
#else
    code = curl_easy_setopt(_pCurl, CURLOPT_PROTOCOLS, bits);
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_REDIR_PROTOCOLS, bits);
#endif
    return code;
}

/*
        CCurlTransfer().
        Constructor.
*/
CCurlTransfer::CCurlTransfer(const std::string& _name)
    : m_Name(_name), m_Status("Idle"), m_AverageSpeed("0 kb/s"), m_HttpCode(0)
{
    g_Log->Info("CCurlTransfer(%s)", _name.c_str());
    memset(errorBuffer, 0, CURL_ERROR_SIZE);
    m_pCurl = curl_easy_init();
    if (!m_pCurl)
        g_Log->Info("Failed to init curl instance.");

    m_pCurlM = curl_multi_init();
    if (!m_pCurlM)
        g_Log->Info("Failed to init curl multi instance.");

    if (m_pCurl != NULL && m_pCurlM != NULL)
        curl_multi_add_handle(m_pCurlM, m_pCurl);
}

/*
        ~CCurlTransfer().
        Destructor.
*/
CCurlTransfer::~CCurlTransfer()
{
    // g_NetworkManager->Remove( this );
    g_Log->Info("~CCurlTransfer()");

    if (m_Headers)
    {
        curl_slist_free_all(m_Headers);
        m_Headers = NULL;
    }

    if (m_pCurlM != NULL && m_pCurl != NULL)
        curl_multi_remove_handle(m_pCurlM, m_pCurl);

    if (m_pCurl != NULL)
    {
        curl_easy_cleanup(m_pCurl);
        m_pCurl = NULL;
    }

    if (m_pCurlM != NULL)
    {
        curl_multi_cleanup(m_pCurlM);
        m_pCurlM = NULL;
    }
}

/*
        Verify.
        User throughout these classes to verify curl integrity.
*/
bool CCurlTransfer::Verify(CURLcode _code)
{
    g_Log->Debug("Verify(%d)", _code);

    if (_code != CURLE_OK)
    {
        Status(curl_easy_strerror(_code));
        return false;
    }

    return true;
}

/*
        VerifyM.
        User throughout these classes to verify curl multi integrity.
*/
bool CCurlTransfer::VerifyM(CURLMcode _code)
{
    g_Log->Debug("VerifyM(%d)", _code);

    if (_code != CURLM_OK && _code != CURLM_CALL_MULTI_PERFORM)
    {
        Status(curl_multi_strerror(_code));
        return false;
    }

    return true;
}

/*
 */
int CCurlTransfer::customProgressCallback(void* _pUserData, double _downTotal,
                                          double _downNow, double _upTotal,
                                          double _upNow)
{
    // g_Log->Info( "customProgressCallback()" );

    if (!g_NetworkManager->SingletonActive() || g_NetworkManager->IsAborted())
        return -1;

    CCurlTransfer* pOut = static_cast<CCurlTransfer*>(_pUserData);
    if (!pOut)
    {
        g_Log->Info("Error, no _pUserData");
        return -1;
    }

    if (g_NetworkManager)
        g_NetworkManager->UpdateProgress(
            pOut,
            ((_downTotal + _upTotal) > 0)
                ? ((_downNow + _upNow) / (_downTotal + _upTotal) * 100)
                : 0,
            _downNow + _upNow);
    return 0;
}

/*
        Proxy().
        Set proxy info used during transfer.
*/
std::string CManager::ProxyUrl()
{
    std::scoped_lock locker(m_Lock);
    return m_ProxyUrl;
}

void CManager::Proxy(const std::string& _url, const std::string& _userName,
                     const std::string& _password)
{
    g_Log->Info("Proxy()");

    if (_url == "")
        return;

    std::scoped_lock locker(m_Lock);

    //  Set proxy url now, which will allow a non-user/pass proxy to be used, as
    //  reported on the forum.
    m_ProxyUrl = _url;

    if (_userName == "" || _password == "")
        return;

    std::stringstream pu;
    pu << _userName << ":" << _password;
    m_ProxyUserPass = pu.str();
}

CURLcode ApplyTimeouts(CURL* _pCurl, const Timeouts& _timeouts)
{
    CURLcode code = curl_easy_setopt(_pCurl, CURLOPT_CONNECTTIMEOUT, _timeouts.connect);
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_LOW_SPEED_TIME, _timeouts.stall);
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_TIMEOUT, _timeouts.total);
    // Without this curl times out name lookups with a signal, which is not safe with
    // threads.
    if (code == CURLE_OK)
        code = curl_easy_setopt(_pCurl, CURLOPT_NOSIGNAL, 1L);
    return code;
}

bool CCurlTransfer::InterruptiblePerform()
{
    CURLMcode _code;
    int running_handles, running_handles_last;
    fd_set fd_read, fd_write, fd_except;
    int max_fd;
    long timeout;
    struct timeval tval, orig_tval;

    _code = curl_multi_perform(m_pCurlM, &running_handles);

    if (!VerifyM(_code))
        return false;

    if (running_handles == 0)
        return true;

    running_handles_last = running_handles;
    _code = CURLM_CALL_MULTI_PERFORM;

    while (1)
    {
        while (_code == CURLM_CALL_MULTI_PERFORM)
        {
            if (!g_NetworkManager->SingletonActive() ||
                g_NetworkManager->IsAborted())
                return false;

            _code = curl_multi_perform(m_pCurlM, &running_handles);
        }

        if (!VerifyM(_code))
            return false;

        if (running_handles < running_handles_last)
            break;

        FD_ZERO(&fd_read);
        FD_ZERO(&fd_write);
        FD_ZERO(&fd_except);

        _code = curl_multi_fdset(m_pCurlM, &fd_read, &fd_write, &fd_except,
                                 &max_fd);

        if (!VerifyM(_code))
            return false;

        if (-1 == max_fd)
        {
            _code = CURLM_CALL_MULTI_PERFORM;
            continue;
        }

        timeout = -1;

#ifdef CURL_MULTI_TIMEOUT
        _code = curl_multi_timeout(m_pCurlM, &timeout);

        if (!VerifyM(_code))
            return false;
#endif

        if (timeout == -1)
            timeout = 100;

        tval.tv_sec = timeout / 1000;
        tval.tv_usec = timeout % 1000 * 1000;

        orig_tval = tval;

        int err;

        if (!g_NetworkManager->SingletonActive() ||
            g_NetworkManager->IsAborted())
            return false;

        while ((err = select(max_fd + 1, &fd_read, &fd_write, &fd_except,
                             &tval)) < 0)
        {
#ifndef WIN32
            if (errno != EINTR)
            {
                return false;
            }
#endif
            if (!g_NetworkManager->SingletonActive() ||
                g_NetworkManager->IsAborted())
                return false;

            // tval should be considered invalid after "select" returns
            tval = orig_tval;
        }

        _code = CURLM_CALL_MULTI_PERFORM;
    }

    return true;
}

void CCurlTransfer::AppendHeader(const std::string& header)
{
    m_Headers = curl_slist_append(m_Headers, header.c_str());
}

/*
        Perform().
        Do the actual transfer.
*/
bool CCurlTransfer::Perform(const std::string& _url)
{
    if (!g_NetworkManager->SingletonActive() || g_NetworkManager->IsAborted())
        return false;

    // Fast path: skip immediately if network is unreachable (instant quit when net is off)
    if (!PlatformUtils::IsInternetReachable()) {
        g_Log->Info("Perform(%s) - skipped, network unreachable", _url.c_str());
        return false;
    }

    std::string url = _url;

    // Nothing may wait on the network while drawing: on the Mac the render thread is the
    // main thread, and a slow response froze the app until macOS killed it (#913).
    if (RenderThread::IsCurrent())
    {
        g_Log->Error("Network request on the render thread, which stops drawing until it "
                     "finishes (#913): %s",
                     url.c_str());
        assert(!"Network request on the render thread (#913)");
    }

    g_Log->Info("Perform(%s)", url.c_str());
    if (!m_pCurl)
        return false;

    g_Log->Info("0x%x", m_pCurl);

#ifdef DEBUG
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_VERBOSE, 1)))
        return false;
#endif

    //	Ask manager to prepare this transfer for us.
    if (!Verify(g_NetworkManager->Prepare(m_pCurl)))
        return false;

    g_Log->Info("Performing '%s'", url.c_str());
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_URL, url.c_str())))
        return false;

    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_NOPROGRESS, 0)))
        return false;
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_PROGRESSFUNCTION,
                                 &CCurlTransfer::customProgressCallback)))
        return false;
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_PROGRESSDATA, this)))
        return false;
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_ERRORBUFFER, errorBuffer)))
        return false;

    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_FOLLOWLOCATION, 1)))
        return false;
    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_MAXREDIRS, 5)))
        return false;

    // Never wait forever on a server that has stopped answering (#913, #894).
    if (!Verify(ApplyTimeouts(m_pCurl, m_Timeouts)))
        return false;

    if (!Verify(curl_easy_setopt(m_pCurl, CURLOPT_HTTPHEADER, m_Headers)))
        return false;

    Status("Active");
    m_CurlCode = CURLE_OK;
    bool success = InterruptiblePerform();
    if (success)
    {
        // The multi interface reports how the transfer ended in a message, not a result.
        int queued = 0;
        while (CURLMsg* message = curl_multi_info_read(m_pCurlM, &queued))
        {
            if (message->msg == CURLMSG_DONE && message->easy_handle == m_pCurl)
                m_CurlCode = message->data.result;
        }
        if (m_CurlCode != CURLE_OK)
        {
            g_Log->Warning("Transfer failed%s: %s (%s)", TimedOut() ? " on a timeout" : "",
                           errorBuffer[0] ? errorBuffer : curl_easy_strerror(m_CurlCode),
                           url.c_str());
        }
    }
    if (m_Headers)
    {
        curl_slist_free_all(m_Headers);
        m_Headers = NULL;
    }

    // if( !Verify( curl_easy_perform( m_pCurl ) ) )
    if (!success)
    {
        g_Log->Warning("%s", errorBuffer);
        Status("Failed");
        return false;
    }
    else
        Status("Completed");

    //	Need to do this to trigger the strings to propagate.
    g_NetworkManager->UpdateProgress(this, 100, 0);

    if (!Verify(
            curl_easy_getinfo(m_pCurl, CURLINFO_RESPONSE_CODE, &m_HttpCode)))
        return false;
    if (m_HttpCode != 200)
    {
        //	Check if the response code is allowed.
        std::vector<uint32_t>::const_iterator it = std::find(
            m_AllowedResponses.begin(), m_AllowedResponses.end(), m_HttpCode);
        if (it == m_AllowedResponses.end())
        {
            switch (m_HttpCode)
            {
            case 500:
                Status("Internal Server Error\n");
                break;
            case 401:
                Status("Authentication failed\n");
                break;

            case 404:
                Status("File not found on server\n");
                break;

            default:
            {
                std::stringstream st;
                st << "Invalid server response [" << m_HttpCode << "]\n";

                Status(st.str());
            }
            break;
            }

            //	Todo, (or not) print the remaining ones :)
            return false;
        }
    }

    // A transfer that died after the status line (a stall timeout, a reset, a body shorter
    // than its Content-Length) still has its 200, but the body is cut short: not a success.
    if (m_CurlCode != CURLE_OK)
    {
        Status("Failed");
        return false;
    }

    double speedUp = 0;
    double speedDown = 0;
    if (!Verify(curl_easy_getinfo(m_pCurl, CURLINFO_SPEED_UPLOAD, &speedDown)))
        return false;
    if (!Verify(curl_easy_getinfo(m_pCurl, CURLINFO_SPEED_DOWNLOAD, &speedUp)))
        return false;

    std::stringstream statusres;
    statusres << "~" << (uint32_t)((speedUp + speedDown) / 1000) << " kb/s";
    m_AverageSpeed = statusres.str();

    g_Log->Info("Perform() complete");

    return true;
}

/*
        CManager().
        Constructor.
*/
CManager::CManager() : m_Aborted(false) {}

/*
        Startup().
        Init network manager.
*/
bool CManager::Startup()
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    // Which libcurl this runs with, and the headers it was built with. On the Mac the library
    // is the system's, so it depends on the user's macOS version (#1010).
    g_Log->Info("libcurl %s (built with %s)", curl_version(), LIBCURL_VERSION);

    m_ProxyUrl = "";
    m_ProxyUserPass = "";

    m_Aborted = false;

    return true;
}

/*
        Startup().
        De-init network manager.
*/
bool CManager::Shutdown()
{
    curl_global_cleanup();
    return true;
}

/*
        Prepare()-
        Called from CCurlTransfer::Perform().
        Sets proxy & http authentication.
*/
CURLcode CManager::Prepare(CURL* _pCurl)
{
    g_Log->Debug("Prepare()");

    std::scoped_lock locker(m_Lock);

    CURLcode code = RestrictToWebProtocols(_pCurl);
    if (code != CURLE_OK)
        return code;

#ifdef _WIN32
    // Schannel hard-fails the TLS handshake when certificate revocation
    // servers are unreachable (common behind AV TLS interception or filtered
    // networks). Soft-fail like browsers do; genuinely revoked certs are still
    // rejected. No-op on non-Schannel curl backends. Covers all dream
    // downloads/uploads, which hit the identical failure on the same machine.
    code = curl_easy_setopt(_pCurl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_REVOKE_BEST_EFFORT);
    if (code != CURLE_OK)
        return code;
#endif

    //	Set proxy url and user/pass if they're defined.
    if (m_ProxyUrl != "")
    {
        code = curl_easy_setopt(_pCurl, CURLOPT_PROXY, m_ProxyUrl.c_str());
        if (code != CURLE_OK)
            return code;

        if (m_ProxyUserPass != "")
            code = curl_easy_setopt(_pCurl, CURLOPT_PROXYUSERPWD,
                                    m_ProxyUserPass.c_str());
    }

    return code;
}

/*
        Abort().
        Sets the abort flags then used by any transfer to abort itself.
*/
void CManager::Abort(void)
{
    std::scoped_lock locker(m_Lock);

    m_Aborted = true;
}

/*
        Abort().
        Sets the abort flags then used by any transfer to abort itself.
*/
bool CManager::IsAborted(void)
{
    std::scoped_lock locker(m_Lock);

    return m_Aborted;
}

/*
        UpdateProgress().
        Called from the callback of each CCurlTransfer instance to update
   progress.
*/
void CManager::UpdateProgress(CCurlTransfer* _pTransfer,
                              const double _percentComplete,
                              const double _bytesTransferred)
{
    // g_Log->Info( "UpdateProgress()" );

    if (!_pTransfer)
        return;

    UpdateProgress(_pTransfer->Name(), _pTransfer->Status(), _percentComplete,
                   _bytesTransferred);
}

void CManager::UpdateProgress(const std::string& _name,
                              const std::string& _status,
                              const double _percentComplete,
                              const double _bytesTransferred)
{
    std::scoped_lock locker(m_Lock);

    std::stringstream tmp;
    tmp << _name;
    if (_status != "Active")
        tmp << "\nDownload status: " << _status;  // Status() drops "Completed"
    else
    {
        tmp << "\nDownload progress: " << (int32_t)_percentComplete << "%";
        if (_bytesTransferred > 1024 * 1024)
            tmp << std::fixed << std::setprecision(1) << " ("
                << (_bytesTransferred / (1024.0 * 1024)) << " MB)";
        else if (_bytesTransferred > 1024)
            tmp << std::fixed << std::setprecision(0) << " ("
                << (_bytesTransferred / (1024.0)) << " kB)";
        else
            tmp << std::fixed << std::setprecision(0) << " ("
                << _bytesTransferred << " B)";
    }

    // g_Log->Info( "Setting progress!" );
    m_ProgressMap[_name] = tmp.str();
}

/*
        Status().
        Creates a string with status for all active transfers.
*/
std::string CManager::Status()
{
    std::scoped_lock locker(m_Lock);

    std::string res = "";

    if (m_ProgressMap.size() == 0)
        return res;

    std::map<std::string, std::string>::iterator iter;
    for (iter = m_ProgressMap.begin(); iter != m_ProgressMap.end();)
    {
        std::string s = iter->second;

        std::string::size_type loc = s.find("Completed", 0);
        if (loc != std::string::npos)
        {
            std::map<std::string, std::string>::iterator next = iter;
            ++next;
            m_ProgressMap.erase(iter);
            iter = next;
        }
        else
        {
            res += s + "\n";
            ++iter;
        }
    }

    if (res.size() > 0)
        res.erase(res.size() - 1);
    return res;
}

/*
        Remove().
        Removes transfer from progressmap.
*/
void CManager::Remove(CCurlTransfer* _pTransfer)
{
    g_Log->Info("Remove()");
    Remove(_pTransfer->Name());
}

void CManager::Remove(const std::string& _name)
{
    std::scoped_lock locker(m_Lock);
    m_ProgressMap.erase(_name);
}

/*
        Encode().
        Url encode a string, returns a new string.
*/
std::string CManager::Encode(const std::string& _src)
{
    g_Log->Info("Encode()");

    const uint8_t dec2hex[16 + 1] = "0123456789ABCDEF";
    const uint8_t* pSrc = (const uint8_t*)_src.c_str();
    const size_t srcLen = _src.length();
    uint8_t* const pStart = new uint8_t[srcLen * 3];
    uint8_t* pEnd = pStart;
    const uint8_t* const srcEnd = pSrc + srcLen;

    for (; pSrc < srcEnd; ++pSrc)
    {
        if (isalnum(*pSrc))
            *pEnd++ = *pSrc;
        else
        {
            //	Escape this char.
            *pEnd++ = '%';
            *pEnd++ = dec2hex[*pSrc >> 4];
            *pEnd++ = dec2hex[*pSrc & 0x0F];
        }
    }

    std::string sResult((char*)pStart, (char*)pEnd);
    delete[] pStart;
    return sResult;
}

}; // namespace Network
