#include "PlatformUtils.h"
#include "clientversion.h"
#include "edream_build_version_generated.h"
#include <Windows.h>
#include <algorithm>
#include <iostream>
#include <windows.h>
#include <wininet.h>
#include <shellapi.h>
#include "ClientIdentity.h"
#include "Log.h"

#include <openssl/md5.h>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <array>
#include <cctype>
#include <cstdio>
#include <mutex>

#include <vector>

static HWND g_win32MsgHwnd = nullptr;
static std::mutex g_mouseCallbackMutex;
static std::function<void(int, int)> g_onMouseMoved;

namespace
{
std::string TrimWhitespace(std::string value)
{
    const auto isWs = [](unsigned char c) { return std::isspace(c) != 0; };
    value.erase(value.begin(),
                std::find_if(value.begin(), value.end(),
                             [&](unsigned char c) { return !isWs(c); }));
    value.erase(std::find_if(value.rbegin(), value.rend(),
                             [&](unsigned char c) { return !isWs(c); })
                    .base(),
                value.end());
    return value;
}

std::string GetEnvVar(const char* key)
{
    if (!key || !*key)
        return {};

    const DWORD required = GetEnvironmentVariableA(key, nullptr, 0);
    if (required == 0)
        return {};

    std::string value(required, '\0');
    const DWORD written =
        GetEnvironmentVariableA(key, value.data(), required);
    if (written == 0)
        return {};

    if (!value.empty() && value.back() == '\0')
        value.pop_back();
    return TrimWhitespace(std::move(value));
}

std::string RunCommandAndGetFirstLine(const char* command)
{
    if (!command || !*command)
        return {};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0))
        return {};

    // Reader handle must not be inherited by child process.
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    std::string cmdLine = "cmd.exe /C ";
    cmdLine += command;
    std::vector<char> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;

    PROCESS_INFORMATION pi{};
    const BOOL created =
        CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);

    // Parent never writes to child stdout/stderr.
    CloseHandle(writePipe);
    writePipe = nullptr;

    if (!created)
    {
        CloseHandle(readPipe);
        return {};
    }

    std::array<char, 512> buffer{};
    std::string output;
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, buffer.data(),
                    static_cast<DWORD>(buffer.size() - 1), &bytesRead, nullptr) &&
           bytesRead > 0)
    {
        output.append(buffer.data(), bytesRead);
        if (output.size() > 8192)
            break;
    }

    CloseHandle(readPipe);
    readPipe = nullptr;

    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (output.empty())
        return {};

    const size_t newline = output.find_first_of("\r\n");
    if (newline != std::string::npos)
        output.resize(newline);
    return TrimWhitespace(std::move(output));
}
} // namespace

void PlatformUtils::Win32SetMessageWindow(void* hwnd)
{
    g_win32MsgHwnd = static_cast<HWND>(hwnd);
}

void PlatformUtils::NotifyMouseMoved(int x, int y)
{
    // Called from WM_MOUSEMOVE and from the frame loop's poll (client_win32.h HandleEvents).
    // Only a change of the screen position counts as a move: Windows also sends
    // WM_MOUSEMOVE when the mouse hasn't moved, and the poll runs every frame.
    static POINT s_lastPos{LONG_MIN, LONG_MIN};
    POINT pos{};
    if (GetCursorPos(&pos))
    {
        if (pos.x == s_lastPos.x && pos.y == s_lastPos.y)
            return;
        s_lastPos = pos;
    }
    std::function<void(int, int)> cb;
    {
        std::lock_guard<std::mutex> lock(g_mouseCallbackMutex);
        cb = g_onMouseMoved;
    }
    if (cb)
        cb(x, y);
}

bool PlatformUtils::IsInternetReachable()
{ 
	// TODO: Implement this
	return true; 
}


std::string PlatformUtils::GetBuildDate()
{
    const std::string fromEnv = GetEnvVar("BUILD_DATE");
    if (!fromEnv.empty())
        return fromEnv;

    const std::string embedded(EDREAM_BUILD_DATE_UTC);
    if (!embedded.empty())
        return embedded;

    return std::string(__DATE__) + " " + __TIME__;
}

std::string PlatformUtils::GetGitRevision()
{
    static const std::string revision = []() -> std::string {
        const std::string fromEnv = GetEnvVar("GIT_REVISION");
        if (!fromEnv.empty())
            return fromEnv;

        const std::string fromBuildRev = GetEnvVar("BUILD_REVISION");
        if (!fromBuildRev.empty())
            return fromBuildRev;

        const std::string embeddedGit(EDREAM_BUILD_GIT_REVISION);
        if (!embeddedGit.empty() && embeddedGit != "unknown")
            return embeddedGit;

        const std::string fromGit = RunCommandAndGetFirstLine(
            "git -C . rev-parse --short HEAD 2>nul");
        if (!fromGit.empty())
            return fromGit;

        return "unknown";
    }();
    return revision;
}

std::string PlatformUtils::GetAppVersion()
{
    static const std::string version = []() -> std::string {
        const std::string fromEnv = GetEnvVar("BUILD_VERSION");
        if (!fromEnv.empty())
            return fromEnv;

        const std::string fromAppVersion = GetEnvVar("APP_VERSION");
        if (!fromAppVersion.empty())
            return fromAppVersion;

        // Semver from WinBuild/build.py (-v / --version) or clientversion.h, compiled in.
        return EDREAM_BUILD_VERSION_SEMVER;
    }();
    return version;
}

// The hardware, not the build: an x64 build emulated on ARM still reports arm64.
// GetNativeSystemInfo can't tell that (it says x64 under emulation), so it's only
// the fallback for Windows older than 10 1709, which lacks IsWow64Process2.
static const char* GetHardwareArch()
{
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    USHORT nativeMachine = IMAGE_FILE_MACHINE_UNKNOWN;
    USHORT processMachine = IMAGE_FILE_MACHINE_UNKNOWN;
    const auto isWow64Process2 = reinterpret_cast<IsWow64Process2Fn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsWow64Process2"));
    if (isWow64Process2 &&
        isWow64Process2(GetCurrentProcess(), &processMachine, &nativeMachine))
    {
        switch (nativeMachine)
        {
        case IMAGE_FILE_MACHINE_AMD64: return "x64";
        case IMAGE_FILE_MACHINE_ARM64: return "arm64";
        case IMAGE_FILE_MACHINE_I386:  return "x86";
        default:                       return "unknown";
        }
    }

    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture)
    {
    case PROCESSOR_ARCHITECTURE_AMD64: return "x64";
    case PROCESSOR_ARCHITECTURE_ARM64: return "arm64";
    case PROCESSOR_ARCHITECTURE_INTEL: return "x86";
    default:                           return "unknown";
    }
}

// Windows 11 still reports major version 10, so the build number is what tells
// them apart. RtlGetVersion because GetVersionEx lies without a manifest.
static std::string GetOSVersion()
{
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion"));
    RTL_OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    if (!rtlGetVersion || rtlGetVersion(&v) != 0)
        return "unknown";
    return std::to_string(v.dwMajorVersion) + "." +
           std::to_string(v.dwMinorVersion) + "." +
           std::to_string(v.dwBuildNumber);
}

std::string PlatformUtils::GetPlatformName()
{
    static const std::string name = std::string("W64 ") +
                                    GetHardwareArch() + " " + GetOSVersion();
    return name;
}

std::string PlatformUtils::GetWorkingDir()
{
    char buffer[MAX_PATH];
    DWORD length = GetCurrentDirectoryA(MAX_PATH, buffer);

    if (length == 0)
    {
        // Handle error case
        g_Log->Error("Failed to get current directory. Error code: %lu",
                     GetLastError());
        return "";
    }

    // Convert backslashes to forward slashes for consistency
    std::string workingDir(buffer);
    std::replace(workingDir.begin(), workingDir.end(), '\\', '/');

    // Ensure path ends with a forward slash
    if (!workingDir.empty() && workingDir.back() != '/')
    {
        workingDir += '/';
    }

    return workingDir;
}

std::string PlatformUtils::GetExeDir()
{
    // GetModuleFileName truncates a path that doesn't fit and returns the buffer's size, so
    // grow the buffer until it fits: a path longer than MAX_PATH used to give nothing.
    std::string path(MAX_PATH, '\0');
    for (;;)
    {
        const DWORD len = GetModuleFileNameA(nullptr, path.data(), (DWORD)path.size());
        if (len == 0)
            return {};
        if (len < path.size())
        {
            path.resize(len);
            break;
        }
        if (path.size() >= 32768)  // The longest path Windows has
            return {};
        path.resize(path.size() * 2);
    }
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

void PlatformUtils::SetCursorHidden(bool _hidden)
{
    // ShowCursor uses a process-global display counter. A single call is not
    // sufficient if other parts of the process have adjusted the counter.
    // Force the counter to the requested visible/hidden state.
    if (_hidden)
    {
        while (ShowCursor(FALSE) >= 0) { /* keep decrementing until hidden */ }
    }
    else
    {
        while (ShowCursor(TRUE) < 0) { /* keep incrementing until visible */ }
    }
}

void PlatformUtils::SetOnMouseMovedCallback(std::function<void(int, int)> _callback)
{
    std::lock_guard<std::mutex> lock(g_mouseCallbackMutex);
    g_onMouseMoved = std::move(_callback);
}

void PlatformUtils::OpenURLExternally(std::string_view _url)
{
    // ShellExecute opens whatever the string names (a program, a file, any URL scheme), so
    // only web links get through (#959). The copy is because a string_view needn't end in a
    // NUL.
    const std::string url(_url);
    // Never as the screensaver (or its preview), which may be all that stands in front of
    // a locked session: someone at the keyboard must not be able to start a browser there.
    // Ctrl+R and Ctrl+B come here straight from the window procedure (security review C1).
    if (ClientIdentity::Mode() == "screensaver")
    {
        g_Log->Warning("Not opening %s: running as the screensaver", url.c_str());
        return;
    }
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0)
    {
        g_Log->Error("Not opening %s: not a web link", url.c_str());
        return;
    }
    // ShellExecute reports success as a value above 32.
    const INT_PTR result = reinterpret_cast<INT_PTR>(
        ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (result <= 32)
        g_Log->Error("Couldn't open %s: ShellExecute failed (%lld)", url.c_str(),
                     static_cast<long long>(result));
}

void PlatformUtils::SetThreadName(std::string_view _name)
{
	// Convert to WSTR 
	std::wstring stemp = std::wstring(_name.begin(), _name.end());
    LPCWSTR sw = stemp.c_str(); 
	
    HRESULT r;
    r = SetThreadDescription(GetCurrentThread(), sw);
}


void PlatformUtils::NotifyError(std::string_view errorMessage)
{
    // TODO : implement this 
    
    // Report the error to Bugsnag
    //[Bugsnag notify:[NSException exceptionWithName:@"Error" reason:nsErrorMessage userInfo:nil]];
}


void PlatformUtils::DispatchOnMainThread(std::function<void()> _func)
{
	// Not implemented, launch on same thread
    //g_Log->Error("DispatchOnMainThread not implemented yet on WIN32");
    _func();
}

CDelayedDispatch::CDelayedDispatch(std::function<void()> _func)
    : m_DispatchTime(0), m_Func(std::move(_func))
{
}

void CDelayedDispatch::Cancel()
{
    std::lock_guard<std::mutex> lock(m_TimerMutex);
    if (g_win32MsgHwnd)
        KillTimer(g_win32MsgHwnd, reinterpret_cast<UINT_PTR>(this));
    m_DispatchTime = 0;
}

void CALLBACK CDelayedDispatch::Win32TimerProc(HWND hwnd, UINT, UINT_PTR idEvent,
                                               DWORD)
{
    KillTimer(hwnd, idEvent);
    auto* self = reinterpret_cast<CDelayedDispatch*>(idEvent);
    if (self)
        self->Win32OnTimerFired();
}

void CDelayedDispatch::Win32OnTimerFired()
{
    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lock(m_TimerMutex);
        if (m_DispatchTime == 0)
            return;
        m_DispatchTime = 0;
        fn = m_Func;
    }
    if (fn)
        fn();
}

void CDelayedDispatch::DispatchAfter(uint64_t _seconds)
{
    std::lock_guard<std::mutex> lock(m_TimerMutex);
    HWND hwnd = g_win32MsgHwnd;
    if (hwnd)
        KillTimer(hwnd, reinterpret_cast<UINT_PTR>(this));

    if (_seconds == 0)
    {
        m_DispatchTime = 0;
        if (m_Func)
            m_Func();
        return;
    }

    if (!hwnd)
        return;

    m_DispatchTime = 1;
    // SetTimer elapse is limited to 0x7FFFFFFF ms (~24.8 days).
    constexpr DWORD kMaxTimerMs = 0x7FFFFFFF;
    const DWORD ms =
        (_seconds > (static_cast<uint64_t>(kMaxTimerMs) / 1000ULL))
            ? kMaxTimerMs
            : static_cast<DWORD>(_seconds * 1000ULL);
    const UINT_PTR timerId = reinterpret_cast<UINT_PTR>(this);
    if (!SetTimer(hwnd, timerId, ms, &CDelayedDispatch::Win32TimerProc))
    {
        g_Log->Warning("CDelayedDispatch::DispatchAfter SetTimer failed");
        m_DispatchTime = 0;
    }
}

// This uses OpenSSL implementation of md5.
// Note : should we have issues on other platforms, boost also has an implementation
std::string PlatformUtils::CalculateFileMD5(const std::string& filepath)
{
    std::ifstream file(filepath, std::ios::binary);
    if (!file)
    {
        return "";
    }

    MD5_CTX context;
    MD5_Init(&context);

    char buffer[1024];
    while (file.read(buffer, sizeof(buffer)))
    {
        MD5_Update(&context, buffer, file.gcount());
    }
    if (file.gcount() > 0)
    {
        MD5_Update(&context, buffer, file.gcount());
    }

    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5_Final(digest, &context);

    std::stringstream ss;
    for (int i = 0; i < MD5_DIGEST_LENGTH; i++)
    {
        ss << std::hex << std::setw(2) << std::setfill('0')
           << static_cast<int>(digest[i]);
    }

    return ss.str();
}
