#ifndef _NETWORKING_H_
#define _NETWORKING_H_

#include <map>
#include <string_view>
#include <vector>

#ifdef WIN32
#pragma comment(lib, "wldap32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "Ws2_32.lib")
#endif

#include <boost/thread.hpp>
#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/multi.h>

#include "Singleton.h"
#include "SmartPtr.h"
#include "base.h"

#ifdef LINUX_GNU
#undef Status
#endif

namespace Network
{

// Links from the server (a dream's video, a redirect) are only ever followed over https
// (#1008). Plain http counts too on an isolated test run against a local mock server:
// ServerConfig turns that on when it accepts an http:// server.
void AllowPlainHttp(bool _allow);
bool PlainHttpAllowed();
// Whether a link the server sent is a web link we may fetch: https://, or http:// where
// that's allowed. Anything else (a file name, a UNC path, file:, ftp:, smb:) is refused.
bool IsWebUrl(std::string_view _url);

/*
        CCurlTransfer.
        Baseclass for curl handled transfers.
*/
// How long a request may take, in seconds (#894). libcurl's own defaults are 300 s to
// connect and no limit after that, so a server or link that goes silent held a request
// for ever. Every request gets one of these three; all the values are here.
//   connect: DNS, TCP and TLS together.
//   stall:   with less than a byte a second for this long, the transfer is dropped. The
//            wait for the server's first byte counts, so this is also how long the server
//            may take to start answering. A slow transfer that keeps moving is left alone.
//   total:   the whole request; 0 for no limit.
struct Timeouts
{
    long connect;
    long stall;
    long total;
};
// What a transfer gets unless it says otherwise: anything that may be large.
constexpr Timeouts kDefaultTimeouts{10, 30, 0};
// Small API calls (hello, quota, links, sign-in): these normally answer in under 2 s.
constexpr Timeouts kQuickTimeouts{10, 20, 30};
// Playlists and dream records: a playlist can have thousands of entries, so the server
// gets a minute to start answering and the transfer as long as it needs.
constexpr Timeouts kLargeTimeouts{10, 60, 0};

// Sets them on a curl handle, with CURLOPT_NOSIGNAL (needed for timeouts on any thread
// but the main one).
CURLcode ApplyTimeouts(CURL* _pCurl, const Timeouts& _timeouts);

class CCurlTransfer
{
    friend class CManager;

    //	Identifier;
    std::string m_Name;
    std::string m_Status;
    std::string m_AverageSpeed;
    long m_HttpCode;
    char errorBuffer[CURL_ERROR_SIZE];
    Timeouts m_Timeouts = kDefaultTimeouts;
    // How the last Perform ended for curl; CURLE_OK when the server answered, whatever
    // its HTTP status.
    CURLcode m_CurlCode = CURLE_OK;

    //	Map of respons codes allowed. This is checkd on failed perform's.
    std::vector<uint32_t> m_AllowedResponses;

  protected:
    CURL* m_pCurl;
    CURLM* m_pCurlM;
    struct curl_slist* m_Headers = NULL;

    bool Verify(CURLcode _code);
    bool VerifyM(CURLMcode _code);
    void Status(const std::string& _status) { m_Status = _status; };

  public:
    CCurlTransfer(const std::string& _name);
    virtual ~CCurlTransfer();

    static int32_t customProgressCallback(void* _pUserData, double _downTotal,
                                          double _downNow, double _upTotal,
                                          double _upNow);

    virtual void AppendHeader(const std::string& header);

    virtual bool InterruptiblePerform();

    virtual bool Perform(const std::string& _url);

    //	Add a response code to the list of allowed ones.
    void Allow(const uint32_t _code) { m_AllowedResponses.push_back(_code); }

    const std::string& Name() const { return m_Name; };
    const std::string& Status() const { return m_Status; };
    long ResponseCode() const { return m_HttpCode; };

    void SetTimeouts(const Timeouts& _timeouts) { m_Timeouts = _timeouts; }
    // The last Perform gave up on a timeout (connect, stall or total): the server or the
    // link isn't answering, and asking again right away would only wait as long again.
    bool TimedOut() const { return m_CurlCode == CURLE_OPERATION_TIMEDOUT; }
    const std::string SpeedString() const { return m_AverageSpeed; };
};

//
class CFileDownloader : public CCurlTransfer
{
    std::string m_Data;
    std::multimap<std::string, std::string> m_ResponseHeaders;
    
  public:
    static int32_t customWrite(void* _pBuffer, size_t _size, size_t _nmemb,
                               void* _pUserData);

    CFileDownloader(const std::string& _name);
    virtual ~CFileDownloader();

    bool SetPostFields(const char* postFields);
    virtual bool Perform(const std::string& _url);
    bool Save(const std::string& _output);

    const std::string& Data() { return m_Data; };
    
    std::string GetResponseHeader(const std::string& headerName) const;
    std::vector<std::string> GetResponseHeaders(const std::string& headerName) const;
    static size_t headerCallback(char* buffer, size_t size, size_t nitems, void* userdata);
};

//
class CFileDownloader_TimeCondition : public CFileDownloader
{
  public:
    CFileDownloader_TimeCondition(const std::string& _name);
    virtual ~CFileDownloader_TimeCondition();

    bool PerformDownloadWithTC(const std::string& _url, const time_t _lastTime);
};

//
class CFileUploader : public CCurlTransfer
{
  public:
    CFileUploader(const std::string& _name);
    virtual ~CFileUploader();

    bool PerformUpload(const std::string& _url, const std::string& _file,
                       const uint32_t _filesize);
};

//	Def some smart pointers for these.
MakeSmartPointers(CCurlTransfer);
MakeSmartPointers(CFileDownloader);
MakeSmartPointers(CFileDownloader_TimeCondition);
MakeSmartPointers(CFileUploader);

/*
        CManager().
        The main manager.
*/
MakeSmartPointers(CManager);
class CManager : public Base::CSingleton<CManager>
{
    friend class Base::CSingleton<CManager>;

    std::mutex m_Lock;

    //	Private constructor accessible only to CSingleton.
    CManager();

    //	No copy constructor or assignment operator.
    NO_CLASS_STANDARDS(CManager);

    //	To keep track of progress.
    std::map<std::string, std::string> m_ProgressMap;

    //	Proxy url and corresponding user/pass.
    std::string m_ProxyUrl, m_ProxyUserPass;

    bool m_Aborted;

  public:
    bool Startup();
    bool Shutdown();
    virtual ~CManager() { m_bSingletonActive = false; };

    const char* Description() { return "Network manager"; };

    //	Called by CCurlTransfer destructors.
    void Remove(CCurlTransfer* _pTransfer);

    //	Session wide proxy settings & user/pass.
    void Proxy(const std::string& _url, const std::string& _userName,
               const std::string& _password);
    //	The proxy url set with Proxy(), "" for none.
    std::string ProxyUrl();

    //	Called for every curl handle before it is used: the protocols it may speak
    // (#1008), the proxy and its authentication.
    CURLcode Prepare(CURL* _pCurl);

    //	Used by the transfers to update progress.
    void UpdateProgress(CCurlTransfer* _pTransfer,
                        const double _percentComplete,
                        const double _bytesTransferred);
    //	Same, for transfers that are not CCurlTransfers.
    void UpdateProgress(const std::string& _name, const std::string& _status,
                        const double _percentComplete,
                        const double _bytesTransferred);
    void Remove(const std::string& _name);

    // Used to abort any curl transfer

    void Abort(void);
    bool IsAborted(void);

    //	Fills in a vector of status strings for all active transfers.
    std::string Status();

    //	Urlencode string.
    static std::string Encode(const std::string& _src);

    //	Threadsafe.
    static CManager* Instance(const char* /*_pFileStr*/,
                              const uint32_t /*_line*/, const char* /*_pFunc*/)
    {
        // printf( "g_NetworkManager( %s(%d): %s )\n", _pFileStr, _line, _pFunc
        // ); fflush( stdout );

        static CManager networkManager;

        if (networkManager.SingletonActive() == false)
        {
            printf("Trying to access shutdown singleton %s\n",
                   networkManager.Description());
        }

        return (&networkManager);
    }
};

}; // namespace Network

//	Helper for less typing...
#define g_NetworkManager                                                       \
    Network::CManager::Instance(__FILE__, __LINE__, __FUNCTION__)

#endif
