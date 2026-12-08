//
//  PlatformUtils.h
//  e-dream
//
//  Created by Tibi Hencz on 12.12.2023.
//

#ifndef PlatformUtils_h
#define PlatformUtils_h

#include "SmartPtr.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <functional>
#include <atomic>
#include <memory>

#ifdef WIN32
#include <Windows.h>
#include <mutex>
#endif

class PlatformUtils
{
  private:
    PlatformUtils() = delete;
    ~PlatformUtils() = delete;

  public:
    /// INFINIDREAM_DATA_DIR, or empty if unset. When set, settings, cache and logs all
    /// live there, and the run is isolated from the installed client (client#733).
    static std::string GetDataDirOverride()
    {
        const char* dir = std::getenv("INFINIDREAM_DATA_DIR");
        return dir ? dir : "";
    }
    static bool IsInternetReachable();
    static std::string GetBuildDate();
    static std::string GetGitRevision();
    static std::string GetAppVersion();
    /// Version and git revision without repeating the tag: the revision alone
    /// when it starts with the version (e.g. "0.16.1-12-gc7171648-dirty"),
    /// otherwise "version (revision)".
    static std::string GetVersionDescription()
    {
        const std::string ver = GetAppVersion();
        const std::string rev = GetGitRevision();
        if (rev.empty() || rev == ver)
            return ver;
        if (rev.rfind(ver + "-", 0) == 0)
            return rev;
        return ver + " (" + rev + ")";
    }
    /// The version line in Settings, the same on every platform (client#849):
    /// "v0.17.2 Wed Nov 18 ...".
    static std::string GetVersionLine()
    {
        return "v" + GetVersionDescription() + " " + GetBuildDate();
    }
    static std::string GetPlatformName();
    static std::string GetWorkingDir();
    static void OpenURLExternally(std::string_view _url);
    static void SetCursorHidden(bool _hidden);
    static void
    SetOnMouseMovedCallback(std::function<void(int, int)> _callback);
    static void SetThreadName(std::string_view _name);
    static void DispatchOnMainThread(std::function<void()> _func);
#ifndef __APPLE__
    /// The folder of the running executable (.exe, .scr or the Linux binary), ending in a
    /// separator, where the app's own files sit; empty if it can't be found. On Windows it's in
    /// the process code page, like the other narrow paths there. Not on the Mac, whose files
    /// are in the app bundle (NSBundle).
    static std::string GetExeDir();
#endif
    static void NotifyError(std::string_view errorMessage);
    static std::string CalculateFileMD5(const std::string& filepath);

#ifdef WIN32
    /// HWND for SetTimer-based delayed work and input hooks (registered from the player window).
    static void Win32SetMessageWindow(void* hwnd);
    /// Called from display WM_MOUSEMOVE (client coordinates).
    static void NotifyMouseMoved(int x, int y);
#endif
};

class CDelayedDispatch
{
    uint64_t m_DispatchTime;
    std::function<void()> m_Func;

#ifdef WIN32
    std::mutex m_TimerMutex;
    void Win32OnTimerFired();
    static void CALLBACK Win32TimerProc(HWND hwnd, UINT uMsg, UINT_PTR idEvent,
                                        DWORD dwTime);
#endif
#if !defined(WIN32) && !defined(MAC)
    // Linux: each DispatchAfter's timer thread holds this, not the object, which can be
    // gone by the time it wakes. The pending dispatch's number, or 0 for none.
    std::shared_ptr<std::atomic<uint64_t>> m_Pending;
#endif

  public:
    CDelayedDispatch(std::function<void()> _func);
#if !defined(WIN32) && !defined(MAC)
    ~CDelayedDispatch();
#endif
    void DispatchAfter(uint64_t _seconds);
    void Cancel();
};

MakeSmartPointers(CDelayedDispatch);

#endif /* PlatformUtils_h */
