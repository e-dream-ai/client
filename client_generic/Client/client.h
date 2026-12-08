#ifndef CLIENT_H_INCLUDED
#define CLIENT_H_INCLUDED

#include <atomic>
#include <chrono>
#include <thread>
#include <iomanip>
#include <sstream>
#include <string>
#include <mutex>
#include <queue>
#include <cstdlib>   // for exit()
#if defined(_WIN32) || defined(_WIN64)
#include <stdlib.h>  // _exit() on Windows
#include <windows.h> // TerminateProcess()
#else
#include <unistd.h>  // for _exit()
#endif
#ifdef __linux__
#include <pwd.h>     // getpwuid(), for HomeFolder()
#endif

#include "Exception.h"
#include "Log.h"
#include "StepTimer.h"
#include "Networking.h"
#include "PlayCounter.h"
#include "Player.h"
#include "Clip.h"
#include "Settings.h"
#include "base.h"
#include "clientversion.h"
#include "storage.h"

#include "ContentDownloader.h"
#include "CrossFade.h"
#include "EDreamClient.h"
#include "Hud.h"
#include "Matrix.h"
#include "../MacBuild/OSD.hpp"
#include "StartupScreen.h"
#include "StatsConsole.h"
#include "TextureFlat.h"
#include "Timer.h"
#include "StringFormat.h"
#include "RenderThread.h"
#include "ClientIdentity.h"

#if defined(WIN32)
#include "FirstTimeSetupWin32.h"
#include "SettingsDialogWin32.h"
#endif

#include "PlatformUtils.h"
#include "CacheManager.h"

// LeakSanitizer (Linux ASan builds, #871). The process ends with _exit(), which skips
// LSan's check at exit, so ForceExitProcess runs it first.
#if defined(__linux__) && !defined(SCREEN_SAVER)
#if defined(__SANITIZE_ADDRESS__)
#define INFINIDREAM_LSAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define INFINIDREAM_LSAN 1
#endif
#endif
#endif
#ifdef INFINIDREAM_LSAN
#include <sanitizer/lsan_interface.h>
// Set by the first ForceExitProcess call: the shutdown watchdog and main() can both get
// there, and only one may run the leak check.
inline std::atomic<bool> g_ForceExitStarted{false};
#endif

// Whether a dream's frontendUrl, which comes from the server (and from the cache), is safe to
// hand to the browser (#959): https only, and only characters a URL may hold, so no quotes,
// spaces or control characters.
inline bool IsSafeWebUrl(std::string_view _url)
{
    constexpr std::string_view kScheme = "https://";
    if (_url.size() <= kScheme.size() || _url.size() > 2048 ||
        _url.substr(0, kScheme.size()) != kScheme)
        return false;
    constexpr std::string_view kAllowed = "-._~:/?#[]@!$&()*+,;=%";
    for (const char c : _url)
    {
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9');
        if (!alnum && kAllowed.find(c) == std::string_view::npos)
            return false;
    }
    return true;
}

#ifdef __linux__
// The user's home folder: $HOME, or the password database's entry when HOME isn't set,
// as under a systemd unit or `env -i` (code review L12). std::string(getenv("HOME"))
// crashed then, before the log was open.
inline std::string HomeFolder()
{
    if (const char* home = getenv("HOME"); home && *home)
        return home;
    if (const passwd* pw = getpwuid(getuid()); pw && pw->pw_dir)
        return pw->pw_dir;
    return "/tmp";
}
#endif

// Flag to cancel the shutdown watchdog when restarting (e.g., after wizard)
inline std::atomic<bool> s_shutdownCancelled{false};

// Ends the process at once, for the shutdown watchdog and the offline fast exit.
// On Windows, _exit() takes the CRT's exit lock. If the main thread has already
// returned from main and is running atexit destructors, it holds that lock, and a
// destructor that blocks (e.g. an io_context waiting on its operations) would
// leave the watchdog waiting on the lock forever. TerminateProcess() needs no CRT
// lock. The macOS screensaver keeps exit(0) so atexit/destructors run.
[[noreturn]] static inline void ForceExitProcess()
{
#if defined(_WIN32) || defined(_WIN64)
    TerminateProcess(GetCurrentProcess(), 0);
    _exit(0); // not reached
#elif defined(SCREEN_SAVER)
    exit(0);
#else
#ifdef INFINIDREAM_LSAN
    if (g_ForceExitStarted.exchange(true))
        for (;;) std::this_thread::sleep_for(std::chrono::hours(1));  // the other caller exits
    // Reports leaks and exits with status 1 (ASan's exitcode) if it finds any.
    __lsan_do_leak_check();
#endif
    _exit(0);
#endif
}

#if defined(WIN32) && defined(_MSC_VER)
#include "../msvc/cpu_usage_win32.h"
#include "../msvc/msvc_fix.h"
#else
#if defined(LINUX_GNU)
#include "cpu_usage_linux.h"
#include <limits.h>
#else
#include "cpu_usage_mac.h"
#endif
#endif

#ifdef MAC
#define FULLSCREEN_MODIFIER_KEY "Command"
// Sparkle update availability check (Mac only)
extern bool ESScreensaver_IsUpdateAvailable(void);
#else
#define FULLSCREEN_MODIFIER_KEY "Control"
// Non-Mac platforms don't have Sparkle
inline bool ESScreensaver_IsUpdateAvailable(void) { return false; }
#endif

typedef void (*ShowPreferencesCallback_t)();
extern void ESSetShowPreferencesCallback(ShowPreferencesCallback_t);
extern void ESShowPreferences();

typedef void (*ShowFirstTimeSetupCallback_t)();
extern void ESSetShowFirstTimeSetupCallback(ShowFirstTimeSetupCallback_t);
extern void ESShowFirstTimeSetup();
extern bool ESHasFirstTimeSetupCallback();

/// Quits the app the way the user would (Cmd-Q on Mac). Registered by the app; used by the
/// test-only "quit" remote-control command, which the client honors only when
/// INFINIDREAM_DATA_DIR is set (client#733). Returns false if no callback is registered.
typedef void (*QuitCallback_t)();
extern void ESSetQuitCallback(QuitCallback_t);
extern bool ESRequestQuit();

#if defined(WIN32)
/// True while the first-run ImGui wizard is active (used to skip game HUD compositing).
bool FirstTimeSetupWin32_IsWizardVisible();
#endif

extern class CElectricSheep* gClientInstance;

inline class CElectricSheep* g_Client() { return gClientInstance; }

inline double SpeedToPerceptualFPS(double speed) {
    return pow(2.0, (speed + 1) / 2);
}

inline float TapsToBrightness(double taps) {
    return pow(2.0, (taps / 40)) - 1 ;
}

// HUD glyphs as UTF-8 bytes. Do not use "\uXXXX" in narrow literals: MSVC may emit ASCII '?'
// when the execution character set cannot encode that code point (HUD then shows "?").
inline const char* HudIndicatorBulletUtf8() noexcept {
    return "\xE2\x97\x8F"; // U+25CF BLACK CIRCLE ●
}

/*
        CElectricSheep().
        Prime mover for the client, used from main.cpp...
*/
class CElectricSheep
{
  private:
    std::atomic<bool> m_TimecodeUpdaterRunning{false};
    std::thread m_TimecodeUpdaterThread;
    std::mutex m_TimecodeHudMutex;

    // Thread-safe command queue for remote control commands.
    // WebSocket events arrive on a background thread; queueing them here
    // ensures they are executed on the main/render thread during HandleEvents,
    // avoiding data races on HudManager state and CATextLayer visibility.
    std::queue<int> m_CommandQueue;
    std::mutex m_CommandQueueMutex;

    // Network indicator state tracking
    bool m_PrevNetworkUp = true;      // Previous network state for transition detection
    bool m_PrevWebsocketUp = true;    // Previous websocket state for transition detection
    double m_NetworkIndicatorEndTime = 0.0;  // When to hide the Net indicator (0 = hidden)
    double m_ServerIndicatorEndTime = 0.0;   // When to hide the Server indicator (0 = hidden)
    double m_ServerIndicatorGraceEndTime = 0.0; // Server stays hidden until the websocket first connects or this time passes (#934)
    bool m_NetworkIndicatorShowGreen = false; // True when showing recovery (green) indicator
    bool m_NetworkWasDown = false;    // True if network has been down since startup (for green recovery)
    bool m_ServerWasDown = false;     // True if server has been down since startup (for green recovery)
    bool m_ServerFirstConnected = false;     // True after first successful websocket connection
    bool m_ServerInitialIndicatorShown = false;  // True after showing initial connection failure indicator
    // A drop shows Net or Server only once it has lasted this long, so a quick bounce, such
    // as a server deploy, shows nothing (#1050).
    static constexpr double kNetIndicatorDelay = 10.0;
    static constexpr double kServerIndicatorDelay = 60.0;
    double m_NetDownSince = 0.0;      // When the network went down (0 = up, or not timing)
    double m_ServerDownSince = 0.0;   // When the websocket dropped after a connection (0 = up)
    bool m_PrevSignedOut = false;                // Previous IsSignedOut(), for the Sign in timer and the Server grace period
    double m_SignInIndicatorEndTime = 0.0;       // When to hide the Sign in indicator (0 = hidden)

    // Update indicator state tracking
    bool m_PrevUpdateAvailable = false;      // Previous update available state for transition detection
    double m_UpdateIndicatorEndTime = 0.0;   // When to hide the update indicator (0 = hidden)

    // Busy indicator state tracking
    double m_BusyIndicatorEndTime = 0.0;     // When to hide the busy indicator (0 = hidden)

    // Disk indicator state tracking
    bool m_PrevDiskSpaceLow = false;         // Previous disk space state for transition detection
    double m_DiskIndicatorEndTime = 0.0;     // When to hide the disk indicator (0 = hidden)

    struct RuntimeDiagnostics
    {
        double nextFastUpdateTime = 0.0;
        double nextSlowUpdateTime = 0.0;
        double nextCacheUpdateTime = 0.0;
        double nextConnectivityUpdateTime = 0.0;
        double nextPerfLogTime = 0.0;
        bool internetConnected = true;
        bool websocketConnected = false;
        bool diskSpaceLow = false;
        std::string diskIndicatorText;  // "Disk full" or "Disk" when diskSpaceLow
        bool updateAvailable = false;
        int cpuUsageTotal = -1;
        int cpuUsageES = -1;
        int gpuUsage = -1;
        int numCores = 1;
        float gpuFrameTimeMs = -1.0f;
        float gpuUtilization = 0.0f;
        size_t cachedDreamCount = 0;
        double cacheSizeGB = 0.0;
        bool cachePrimed = false;
        std::string serverStatus;
        std::string downloadStatus;
        uint64_t frameCount = 0;
        double frameTimeAccum = 0.0;
        double hudTimeAccum = 0.0;
        bool perfLoggingEnabled = false;
    };
    RuntimeDiagnostics m_RuntimeDiagnostics;

  protected:
    ESCpuUsage m_CpuUsage;
    double m_LastCPUCheckTime;
    int m_CpuUsageTotal;
    int m_CpuUsageES;
    int m_GpuUsage;
    int m_HighCpuUsageCounter;
    int m_CpuUsageThreshold;
    // Shown in the transfers block until the background downloader runs
    // ("Preparing downloader...", "Downloading disabled", ...).
    std::string m_DownloaderIdleText;
    bool m_MultipleInstancesMode;
    bool m_CachedOnlyMode = false;
    bool m_StartFullscreen = false;  // Linux/Windows: start fullscreen (--fullscreen); default is windowed
    bool m_OfflineDueToNoInternetOnly = false;  // true when m_MultipleInstancesMode was set only because internet was down (don't show Busy in that case)
    bool m_bConfigMode;
    bool m_bIsPreview;
    bool m_SeamlessPlayback;
    bool m_bPaused;
    bool m_bFullScreen;
    // Hiding the idle cursor in fullscreen (Startup). Mouse moves may come from another
    // thread than the timer (Linux), hence the atomics.
    static constexpr int64_t kCursorIdleMs = 5000;
    static int64_t SteadyNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    std::atomic<int64_t> m_LastMouseMoveMs{0};
    std::atomic<bool> m_HideCursorArmed{false};  // the timer is pending
    std::atomic<bool> m_CursorHidden{false};     // this code hid it
    spCDelayedDispatch m_HideCursorDispatch;
    Base::CTimer m_Timer;
    Base::CTimer m_F1F4Timer;
    // Track per-frame wall time to derive smooth in-frame timecode without relying on clip elapsed time.
    double m_FrameStartWallTime = 0.0;
    uint32_t m_LastFrameIdxForHud = 0;
    bool m_HaveFrameStartTime = false;

    Hud::spCHudManager m_HudManager;
    Hud::spCStartupScreen m_StartupScreen;

    //	The base framerate(from config).
    double m_PlayerFps;

    //	Potentially adjusted framerate(from <- and -> keys)
    double m_CurrentFps;
    double m_OriginalFps;

    // We use perceptual FPS here which don't take into account per dream activity level
    double m_PerceptualFPS;
    
    
    // internal brightness counter
    int m_Brightness = 0;
    
    //	Default root directory, ie application data.
    std::string m_AppData;

    //	Default application working directory.
    std::string m_WorkingDir;

    // Our OSD
    Hud::spCOSD m_spOSD;
    Hud::spCBufferingIndicator m_spBufferingIndicator;
    uint64_t m_AwaitContentBaseline = 0;
    double m_AwaitContentDeadline = 0.0;  // 0 = not waiting for new content
    double m_AwaitContentStart = 0.0;

    int m_StatsCodeCounter;

    Hud::spCCrossFade m_spCrossFade;

    std::string m_HudFontName;
    // HUD text height in font units (see CFontDescription::Height). Windows units draw larger
    // than Mac points on a similar screen, so it uses a smaller number for the same size.
#ifdef WIN32
    static constexpr uint32_t kHudFontSize = 20;
#else
    static constexpr uint32_t kHudFontSize = 24;
#endif

#ifdef DO_THREAD_UPDATE
    boost::barrier* m_pUpdateBarrier;

    boost::thread_group* m_pUpdateThreads;

    std::mutex m_BarrierMutex;
#endif

    //	Replace m_AppData if INFINIDREAM_DATA_DIR is set. Call before anything reads it.
    void ApplyDataDirOverride()
    {
        std::string dir = PlatformUtils::GetDataDirOverride();
        if (dir.empty())
            return;
        if (dir.back() != '/' && dir.back() != '\\')
            dir += '/';
        TupleStorage::IStorageInterface::CreateFullDirectory(dir);
        m_AppData = dir;
    }

    //	Init tuplestorage.
    bool InitStorage(bool _bReadOnly = false)
    {
        g_Log->Info("InitStorage()");
        if (g_Settings()->Init(m_AppData, m_WorkingDir, _bReadOnly) == false)
            return false;

        //	Trigger this to exist in the settings.
        // We reset the installdir at launch here, ensuring the bundle can be moved around
        g_Settings()->Set("settings.app.InstallDir", m_WorkingDir);
        g_Settings()->Storage()->Commit();
        return true;
    }

    //	Attach log.
    void AttachLog()
    {
        TupleStorage::IStorageInterface::CreateFullDirectory(m_AppData +
                                                             "Logs/");
        if (g_Settings()->Get("settings.app.log", true))
            g_Log->Attach(m_AppData + "Logs/", m_MultipleInstancesMode);

        g_Log->Info("AttachLog()");
        g_Log->Info("******************* %s %s %s\n",
                    PlatformUtils::GetAppVersion().c_str(),
                    PlatformUtils::GetGitRevision().c_str(),
                    PlatformUtils::GetBuildDate().c_str());
        g_Log->Info("Platform: %s", PlatformUtils::GetPlatformName().c_str());
        if (!PlatformUtils::GetDataDirOverride().empty())
            g_Log->Info("Data dir overridden by INFINIDREAM_DATA_DIR: %s", m_AppData.c_str());
    }

  public:
    CElectricSheep()
    {
        PlatformUtils::SetThreadName("Main");
        m_CpuUsageTotal = -1;
        m_CpuUsageES = -1;
        m_GpuUsage = -1;
        m_CpuUsageThreshold = 50;
        m_HighCpuUsageCounter = 0;
        m_StatsCodeCounter = 0;
        m_bConfigMode = false;
        m_bIsPreview = false;
        m_bFullScreen = false;
        m_MultipleInstancesMode = false;
        printf("CElectricSheep()\n");

#ifndef LINUX_GNU
        m_AppData = "./.e-dream/";
        m_WorkingDir = "./";
#else
        m_AppData = HomeFolder() + "/.e-dream/";
        m_WorkingDir = SHAREDIR;
#endif
#ifdef DO_THREAD_UPDATE
        m_pUpdateBarrier = nullptr;
        m_pUpdateThreads = nullptr;
#endif
        gClientInstance = this;
    }

    virtual ~CElectricSheep() {}

    // How the client is running, sent as Edream-Client-Mode (#907): "app",
    // "screensaver" or "wallpaper". Platforms that can run as more than the app override it.
    virtual std::string ClientMode() const { return "app"; }

    Hud::spCHudManager GetHudManager() const { return m_HudManager; }
    
    bool IsMultipleInstancesMode() {
        return m_MultipleInstancesMode;
    }
    
    void ForceMultipleInstancesMode(bool force) {
        m_MultipleInstancesMode = force;
    }

    void SetCachedOnlyMode(bool val) {
        m_CachedOnlyMode = val;
    }

    void SetStartFullscreen(bool val) {
        m_StartFullscreen = val;
    }
    
    virtual void SetIsPreview(bool _isPreview) {
        m_bIsPreview = _isPreview;
    }
    
    virtual bool IsPreview() const {
        return m_bIsPreview;
    }
    
    void CreateHud()
    {
        //    Get hud font name.
        m_HudFontName = g_Settings()->Get(
            "settings.player.m_HudFontName", std::string("Lato"));

        m_HudManager = std::make_shared<Hud::CHudManager>();
    }
    
    void AddHelpHud()
    {
        m_HudManager->Add("helpmessage", std::make_shared<Hud::CStatsConsole>(
                                             Base::Math::CRect(1, 1),
                                             m_HudFontName, kHudFontSize));
        m_HudManager->Hide("helpmessage");
        Hud::spCStatsConsole spHelpMessage =
            std::dynamic_pointer_cast<Hud::CStatsConsole>(
                m_HudManager->Get("helpmessage"));
#define BK(k) k
        spHelpMessage->Add(new Hud::CStringStat(
            "message",
            "infinidream: visuals for your vibe\n\n"
#ifdef SCREEN_SAVER
            "Use the remote control to interact.\n\n"
#else
            "Use the remote control or keyboard to interact.\n\n"
#endif
            "Keyboard Commands:",
            ""));

        // One entry per row, so the two columns can't get out of step.
        static const std::pair<const char*, const char*> kKeyRows[] = {
            {BK("A") ": Slower playback", BK("Up") ": Like this dream"},
            {BK("D") ": Faster playback", BK("Down") ": Dislike and delete"},
            {BK("J") ": Skip 10 seconds back", BK("Left") ": Previous dream"},
            {BK("L") ": Skip 10 seconds forward", BK("Right") ": Next dream"},
            {BK("R") ": Repeat current dream", BK("H") ": Shuffle mode"},
            {BK("C") ": Show credit", BK("B") ": Report this dream"},
#ifdef LINUX_GNU
            {BK("V") ": Open web source", BK("F") ": Toggle full screen"},
#else
            {BK("V") ": Open web source", BK(FULLSCREEN_MODIFIER_KEY "-F") ": Toggle full screen"},
#endif
            {BK("F1") ": Help (this page)", BK("F2") ": Status overlay"},
        };
        std::string keysLeft, keysRight;
        for (const auto& row : kKeyRows)
        {
            if (!keysLeft.empty())
            {
                keysLeft += "\n";
                keysRight += "\n";
            }
            keysLeft += row.first;
            keysRight += row.second;
        }
        spHelpMessage->Add(new Hud::CStringStat("keys-left", keysLeft, ""));
        spHelpMessage->AddColumn(new Hud::CStringStat("keys-right", keysRight, ""), "keys-left");

        spHelpMessage->Add(new Hud::CStringStat(
            "more-keys",
            "\n"
            BK(FULLSCREEN_MODIFIER_KEY "-R") ": Open remote control\n"
            BK(FULLSCREEN_MODIFIER_KEY "-B") ": Browse playlists\n"
            BK(FULLSCREEN_MODIFIER_KEY "-Comma") ": Open settings"
#ifdef LINUX_GNU
            "\n" BK(FULLSCREEN_MODIFIER_KEY "-Q") ": Quit"
#endif
            ,
            ""));
#undef BK

        spHelpMessage->Add(
            new Hud::CStringStat("version", "\nVersion: ",
                                 PlatformUtils::GetVersionDescription() +
                                     " " + PlatformUtils::GetBuildDate()));
    }
    
    void AddDreamStatsHud()
    {
        m_HudManager->Add("dreamstats", std::make_shared<Hud::CStatsConsole>(
                                            Base::Math::CRect(1, 1),
                                            m_HudFontName, kHudFontSize));
        m_HudManager->Hide("dreamstats");
        Hud::spCStatsConsole spStats = std::dynamic_pointer_cast<Hud::CStatsConsole>(
            m_HudManager->Get("dreamstats"));
        spStats->Add(new Hud::CStringStat("loginstatus", "", "Not signed in"));
        spStats->Add(
            new Hud::CStringStat("all", "Content cache: ", "unknown..."));
        if (m_MultipleInstancesMode == true)
            m_DownloaderIdleText = "Downloading disabled, already open";
        else if (g_Settings()->Get("settings.content.download_mode", true) ==
                 false)
            m_DownloaderIdleText = "Downloading disabled";
        else
            m_DownloaderIdleText = "Preparing downloader...";
        // Active transfers, or the downloader's status when there are none.
        spStats->Add(new Hud::CStringStat("transfers", "",
                                          m_DownloaderIdleText + "\n "));
        spStats->Add(new Hud::CStringStat("preloading", "", ""));

        spStats->Add(new Hud::CStringStat("zzacpu", "CPU: ", "measuring..."));
        spStats->Add(new Hud::CStringStat("zzagpu2", "GPU: ", "measuring..."));
        spStats->Add(
            new Hud::CStringStat("uptime", "\nClient uptime: ", "...."));
        spStats->Add(
            new Hud::CStringStat("decodefps", "Decoding video at ", "? fps"));
        spStats->Add(
            new Hud::CStringStat("perceptualfps", "Perceptual speed ", "? fps"));

        spStats->Add(new Hud::CStringStat("currentplaylist", "\nPlaylist: ", "None"));
        spStats->Add(new Hud::CStringStat("playlistposition", "Position: ", "None"));
        spStats->Add(new Hud::CStringStat("playbackmode", "Mode: ", "Normal"));

        spStats->Add(
            new Hud::CStringStat("activityLevel", "Activity level: ", "1.00"));
        spStats->Add(new Hud::CStringStat("playHead", "", "00m00s/00m00s"));

        int32_t displayMode =
            g_Settings()->Get("settings.player.DisplayMode", 2);
        std::string rendererDesc = "Renderer";
        if (auto spRenderer = g_Player().Renderer())
            rendererDesc = spRenderer->Description();
        if (displayMode == 2)
            spStats->Add(
                new Hud::CAverageCounter("displayfps",
                                         rendererDesc +
                                             " piecewise cubic display at ",
                                         " fps", 1.0));
        else if (displayMode == 1)
            spStats->Add(
                new Hud::CAverageCounter("displayfps",
                                         rendererDesc +
                                             " piecewise linear display at ",
                                         " fps", 1.0));
        else
            spStats->Add(new Hud::CAverageCounter(
                "displayfps",
                rendererDesc + " display at ", " fps",
                1.0));
    }
    
    void AddCreditsHud()
    {
        auto creditsConsole = std::make_shared<Hud::CStatsConsole>(
                                              Base::Math::CRect(1, 1),
                                              m_HudFontName, kHudFontSize);
        m_HudManager->Add("dreamcredits", creditsConsole);
        m_HudManager->Hide("dreamcredits");

        // Add left-aligned stats
        creditsConsole->Add(new Hud::CStringStat("credits-title", "", ""));
        creditsConsole->Add(new Hud::CStringStat("credits-artist", "", ""));
        creditsConsole->Add(new Hud::CStringStat("credits-playlist", "", ""));
        creditsConsole->Add(new Hud::CStringStat("credits-mode", "", ""));
        // Empty bottom row: the buffering moon (CBufferingIndicator) sits at its right end.
        creditsConsole->Add(new Hud::CStringStat("credits-download-base", "", " "));

        // Add right-aligned stats with explicit alignment
        // Move most stats down one row to avoid overlap with long titles
        creditsConsole->Add(new Hud::CStringStat("credits-track", "", ""), true, Hud::TextColor(), "credits-title");
        creditsConsole->Add(new Hud::CStringStat("credits-time", "", ""), true, Hud::TextColor(), "credits-artist");
        creditsConsole->Add(new Hud::CStringStat("credits-fps", "", ""), true, Hud::TextColor(), "credits-playlist");
        // Indicator order (left to right): Busy, Net, Server, Disk, Update
        creditsConsole->Add(new Hud::CStringStat("credits-busy", "", ""), true, Base::Math::CVector4(1, 0, 0, 1), "credits-mode");  // Red busy indicator
        creditsConsole->Add(new Hud::CStringStat("credits-net", "", ""), true, Hud::TextColor(), "credits-mode");
        creditsConsole->Add(new Hud::CStringStat("credits-server", "", ""), true, Hud::TextColor(), "credits-mode");
        creditsConsole->Add(new Hud::CStringStat("credits-dsk", "", ""), true, Hud::TextColor(), "credits-mode");
        creditsConsole->Add(new Hud::CStringStat("credits-upd", "", ""), true, Base::Math::CVector4(1, 1, 0, 1), "credits-mode");  // Yellow update indicator
    }
    
    void AddNetworkIndicatorHud()
    {
        // Create a separate HUD for network status indicator (shown outside credits overlay)
        auto networkConsole = std::make_shared<Hud::CStatsConsole>(
                                              Base::Math::CRect(1, 1),
                                              m_HudFontName, kHudFontSize);
        m_HudManager->Add("network-indicator", networkConsole);
        // A full disk can keep the player from ever starting (#664); the indicators
        // must still say why.
        networkConsole->RenderBeforePlayerStarts(true);
        m_HudManager->Hide("network-indicator");

        // Add rows to match credits console structure for same vertical positioning
        // Credits has 5 rows: title, artist, playlist, mode, download-base
        // Indicators align to "mode" row (4th row, 2nd from bottom)
        // We need same structure so indicators appear at same Y position
        // Using transparent color (alpha=0) so placeholder text is invisible
        networkConsole->Add(new Hud::CStringStat("net-row1", "", " "), false, Base::Math::CVector4(0, 0, 0, 0));  // title row
        networkConsole->Add(new Hud::CStringStat("net-row2", "", " "), false, Base::Math::CVector4(0, 0, 0, 0));  // artist row
        networkConsole->Add(new Hud::CStringStat("net-row3", "", " "), false, Base::Math::CVector4(0, 0, 0, 0));  // playlist row
        networkConsole->Add(new Hud::CStringStat("net-row4", "", " "), false, Base::Math::CVector4(0, 0, 0, 0));  // mode row - indicators here
        networkConsole->Add(new Hud::CStringStat("net-row5", "", " "), false, Base::Math::CVector4(0, 0, 0, 0));  // download-base row

        // Add right-aligned indicators on the mode row (row4)
        // Indicator order (left to right): Disk, Busy, Net, Server, Update
        networkConsole->Add(new Hud::CStringStat("net-indicator-dsk", "", ""), true, Base::Math::CVector4(1, 0, 0, 1), "net-row4");
        networkConsole->Add(new Hud::CStringStat("net-indicator-busy", "", ""), true, Base::Math::CVector4(1, 0, 0, 1), "net-row4");
        networkConsole->Add(new Hud::CStringStat("net-indicator-net", "", ""), true, Base::Math::CVector4(1, 0, 0, 1), "net-row4");
        networkConsole->Add(new Hud::CStringStat("net-indicator-server", "", ""), true, Base::Math::CVector4(1, 0, 0, 1), "net-row4");
        networkConsole->Add(new Hud::CStringStat("net-indicator-upd", "", ""), true, Base::Math::CVector4(1, 1, 0, 1), "net-row4");
    }
    
    // Show Net indicator for a specific duration
    // duration_seconds: how long to show (30 for startup/down, 5 for action/recovery)
    // show_green: true for recovery (down->up transition), false for down state
    void ShowNetworkIndicator(double duration_seconds, bool show_green = false)
    {
        m_NetworkIndicatorEndTime = m_Timer.Time() + duration_seconds;
        m_NetworkIndicatorShowGreen = show_green;
        if (auto spIndicator = m_HudManager->Get("network-indicator"))
            spIndicator->Visible(true);
    }
    
    void HideNetworkIndicator()
    {
        m_NetworkIndicatorEndTime = 0.0;
        if (auto spIndicator = m_HudManager->Get("network-indicator"))
            spIndicator->Visible(false);
    }

    // Show Server indicator for a specific duration
    void ShowServerIndicator(double duration_seconds)
    {
        m_ServerIndicatorEndTime = m_Timer.Time() + duration_seconds;
        if (auto spIndicator = m_HudManager->Get("network-indicator"))
            spIndicator->Visible(true);
    }

    void HideServerIndicator()
    {
        m_ServerIndicatorEndTime = 0.0;
    }

    // Show update indicator for a specific duration (similar to network indicator)
    void ShowUpdateIndicator(double duration_seconds)
    {
        m_UpdateIndicatorEndTime = m_Timer.Time() + duration_seconds;
    }

    void HideUpdateIndicator()
    {
        m_UpdateIndicatorEndTime = 0.0;
    }

    void InitializeDiagnostics()
    {
        m_RuntimeDiagnostics = RuntimeDiagnostics{};
        m_RuntimeDiagnostics.perfLoggingEnabled =
            getenv("INFINIDREAM_PERF_LOG") != nullptr;
    }

    bool IsHudVisible(const char* hudId) const
    {
        if (!m_HudManager)
            return false;
        if (auto hud = m_HudManager->Get(hudId))
            return hud->Visible();
        return false;
    }

    void RefreshConnectivityState(double now, bool force = false)
    {
        if (!force && now < m_RuntimeDiagnostics.nextConnectivityUpdateTime)
            return;

        m_RuntimeDiagnostics.internetConnected = PlatformUtils::IsInternetReachable();
        m_RuntimeDiagnostics.websocketConnected =
            m_RuntimeDiagnostics.internetConnected &&
            EDreamClient::IsWebSocketConnected();
        m_RuntimeDiagnostics.nextConnectivityUpdateTime = now + 0.5;
    }

    void RefreshFastDiagnostics(double now, bool force = false)
    {
        if (!force && now < m_RuntimeDiagnostics.nextFastUpdateTime)
            return;

        m_CpuUsage.GetAppCpuUsage(m_CpuUsageES, m_CpuUsageTotal);
        m_GpuUsage = m_CpuUsage.GetGpuUsage();

        m_RuntimeDiagnostics.cpuUsageES = m_CpuUsageES;
        m_RuntimeDiagnostics.cpuUsageTotal = m_CpuUsageTotal;
        m_RuntimeDiagnostics.gpuUsage = m_GpuUsage;
        m_RuntimeDiagnostics.numCores = m_CpuUsage.GetNumCores();
        m_RuntimeDiagnostics.gpuFrameTimeMs =
            g_Player().Renderer()->GetGPUFrameTimeMs();
        m_RuntimeDiagnostics.gpuUtilization =
            g_Player().Renderer()->GetGPUUtilization();
        m_RuntimeDiagnostics.nextFastUpdateTime = now + 0.5;
    }

    void RefreshSlowDiagnostics(double now, bool force = false)
    {
        if (!force && now < m_RuntimeDiagnostics.nextSlowUpdateTime)
            return;

        RefreshConnectivityState(now, force);
        m_RuntimeDiagnostics.diskSpaceLow =
            g_ContentDownloader().m_gDownloader.IsDiskSpaceLow();
        m_RuntimeDiagnostics.diskIndicatorText =
            g_ContentDownloader().m_gDownloader.DiskIndicatorText();
        m_RuntimeDiagnostics.updateAvailable = ESScreensaver_IsUpdateAvailable();
        m_RuntimeDiagnostics.nextSlowUpdateTime = now + 2.0;
    }

    void RefreshCacheDiagnostics(double now, bool force = false)
    {
        if (!force && now < m_RuntimeDiagnostics.nextCacheUpdateTime)
            return;

        Cache::CacheManager& cm = Cache::CacheManager::getInstance();
        if (cm.dreamCount() > 0)
        {
            m_RuntimeDiagnostics.cachedDreamCount = cm.getCachedDreamCount();
            m_RuntimeDiagnostics.cacheSizeGB = cm.getCacheSize();
            m_RuntimeDiagnostics.cachePrimed = true;
        }
        else
        {
            m_RuntimeDiagnostics.cachedDreamCount = 0;
            m_RuntimeDiagnostics.cacheSizeGB = 0.0;
            m_RuntimeDiagnostics.cachePrimed = false;
        }
        m_RuntimeDiagnostics.nextCacheUpdateTime = now + 5.0;
    }

    void MaybeLogFramePerf(double now, double frameStartTime, double hudStartTime)
    {
        m_RuntimeDiagnostics.frameCount++;
        m_RuntimeDiagnostics.frameTimeAccum += now - frameStartTime;
        m_RuntimeDiagnostics.hudTimeAccum += now - hudStartTime;

        if (!m_RuntimeDiagnostics.perfLoggingEnabled ||
            now < m_RuntimeDiagnostics.nextPerfLogTime)
            return;

        if (m_RuntimeDiagnostics.frameCount > 0)
        {
            const double avgFrameMs =
                (m_RuntimeDiagnostics.frameTimeAccum * 1000.0) /
                static_cast<double>(m_RuntimeDiagnostics.frameCount);
            const double avgHudMs =
                (m_RuntimeDiagnostics.hudTimeAccum * 1000.0) /
                static_cast<double>(m_RuntimeDiagnostics.frameCount);
            const double avgFps =
                (m_RuntimeDiagnostics.frameTimeAccum > 0.0)
                    ? (static_cast<double>(m_RuntimeDiagnostics.frameCount) /
                       m_RuntimeDiagnostics.frameTimeAccum)
                    : 0.0;

            g_Log->Info(
                "Perf: avg=%.2fms %.2ffps hud=%.2fms cpu=%d%% total=%d%% gpu=%.2fms",
                avgFrameMs, avgFps, avgHudMs,
                m_RuntimeDiagnostics.cpuUsageES,
                m_RuntimeDiagnostics.cpuUsageTotal,
                m_RuntimeDiagnostics.gpuFrameTimeMs);
        }

        m_RuntimeDiagnostics.frameCount = 0;
        m_RuntimeDiagnostics.frameTimeAccum = 0.0;
        m_RuntimeDiagnostics.hudTimeAccum = 0.0;
        m_RuntimeDiagnostics.nextPerfLogTime = now + 5.0;
    }

    // Called when user performs an action that needs network (like, dislike, report)
    // Shows indicator for 5s if network is down
    void CheckNetworkForUserAction()
    {
        RefreshConnectivityState(m_Timer.Time(), true);
        bool internetConnected = m_RuntimeDiagnostics.internetConnected;
        bool wsConnected = m_RuntimeDiagnostics.websocketConnected;
        
        if (!internetConnected)
        {
            ShowNetworkIndicator(5.0, false);  // Show red Net indicator for 5 seconds
        }
        // Signed out, the websocket is never opened: the Sign in indicator says why.
        if (!wsConnected && !IsSignedOut())
        {
            ShowServerIndicator(5.0);  // Show red Server indicator for 5 seconds
        }
    }

    // Signed out for good: not while the first auth attempt is running, and not
    // while a transient auth failure is being retried (the server may be down;
    // Server shows then). The websocket opens only once signed in (#969).
    static bool IsSignedOut()
    {
        return EDreamClient::HasCompletedInitialAuth() &&
               !EDreamClient::IsLoggedIn() &&
               !EDreamClient::IsAuthRetryPending();
    }
    
    void AddOSDHud()
    {
        // We pass min max values for speed and brightness
        m_spOSD = std::make_shared<Hud::COSD>(Base::Math::CRect(1, 1), 0, 9, -13, 13);

        // Its own entry, never shared with m_spOSD: the two used to be one
        // object, so any OSD popup cancelled the buffering icon (client#732).
        m_spBufferingIndicator = std::make_shared<Hud::CBufferingIndicator>(kHudFontSize);
        m_HudManager->Add("buffering-indicator", m_spBufferingIndicator);
    }
    
    void SetupFramerate()
    {
        m_PerceptualFPS =
            g_Settings()->Get("settings.player.perceptual_fps", 20.);

        // We give the perceptual FPS to the player, and it is its job to adjust it with dream level
        g_Player().SetPerceptualFPS(m_PerceptualFPS);
        m_PerceptualFPS = g_Player().GetPerceptualFPS();
    }
    
    // The system's proxy for our server, as CURLOPT_PROXY takes it, or "" for none. There is
    // no proxy setting of our own (#974). Linux has no one system setting: libcurl follows
    // the http_proxy / https_proxy variables by itself, so this stays empty there.
    virtual std::string SystemProxy() { return std::string(); }

    void SetupProxy()
    {
        const std::string proxy = SystemProxy();
        if (!proxy.empty())
        {
            g_Log->Info("Using the system proxy %s", proxy.c_str());
            g_NetworkManager->Proxy(proxy, "", "");
        }
    }

    //
    virtual bool Startup()
    {
        // Cancel any pending shutdown watchdog (e.g., when restarting after wizard)
        s_shutdownCancelled.store(true);

        // Ensure storage is read-only when in busy mode (e.g. Mac preview forced after constructor)
        InitStorage(m_MultipleInstancesMode);

        // Before the network starts, so every request carries them (#907, #910).
        // The install ID is made on first run. Only the instance holding the lock writes
        // settings, so a read-only instance that finds none uses a new one for this run.
        ClientIdentity::SetMode(ClientMode());
        std::string clientId = g_Settings()->Get("settings.app.client_id", std::string(""));
        if (!ClientIdentity::IsUuid(clientId))
        {
            clientId = ClientIdentity::NewUuid();
            g_Settings()->Set("settings.app.client_id", clientId);
            g_Settings()->Storage()->Commit();
            g_Log->Info("Created client id %s", clientId.c_str());
        }
        ClientIdentity::SetId(clientId);
        g_Log->Info("Client id %s, mode %s", clientId.c_str(), ClientIdentity::Mode().c_str());

        m_CpuUsageThreshold =
            g_Settings()->Get("settings.player.cpuusagethreshold", 50);

        if (m_MultipleInstancesMode == false)
        {
            g_NetworkManager->Startup();

            //	Set proxy info.
            SetupProxy();
        }

        g_Player().SetMultiDisplayMode(
            (CPlayer::MultiDisplayMode)g_Settings()->Get(
                "settings.player.MultiDisplayMode", 0));

#ifdef LINUX_GNU
        // Linux/headless: pre-check auth / cache state before the window opens.
        if (m_CachedOnlyMode)
        {
            // --cached: play locally cached videos without a session.
            Cache::CacheManager& cmPre = Cache::CacheManager::getInstance();
            cmPre.loadDiskCachedFromJson();
            size_t cachedCount = cmPre.getCachedDreamCount();
            double cachedGB    = cmPre.getCacheSize();
            if (cachedCount == 0 && cachedGB < 0.001)
            {
                fprintf(stderr, "No cached videos found. Run without --cached first to download content.\n");
                return false;
            }
            printf("No sealed session token — cycling through %zu (%.1f GB) of cached videos.\n",
                   cachedCount, cachedGB);
            m_MultipleInstancesMode = true;  // forces offline mode through the rest of Startup()
        }
        else
        {
            std::string sealedSession = g_Settings()->Get("settings.content.sealed_session", std::string(""));
            if (sealedSession.empty())
            {
                // Try to get a sealed session interactively before the window opens.
                // Skip the console path entirely if a GUI wizard is registered — it will
                // handle auth after the window opens.
                if (!ESHasFirstTimeSetupCallback())
                {
                    if (!EDreamClient::LoginWithMagicLinkCode())
                    {
                        // Magic link not available (no credentials, no tty, or user declined).
                        // Fall back to API key if one is configured.
                        const char* envKey = getenv("INFINIDREAM_API_KEY");
                        std::string storedKey = g_Settings()->Get("settings.content.api_key", std::string(""));
                        if (!((envKey && *envKey) || !storedKey.empty()))
                        {
                            fprintf(stderr,
                                "\nNo sealed session or API key found.\n"
                                "Options:\n"
                                "  1. Run interactively to be prompted for your email and log in\n"
                                "  2. Set INFINIDREAM_API_KEY environment variable\n"
                                "  3. Run with --cached to play locally cached videos\n");
                            return false;
                        }
                        fprintf(stderr, "Warning: no sealed session token — video downloads may not work with API key only.\n");
                    }
                    // else: LoginWithMagicLinkCode() succeeded — sealed session now in settings
                }
            }
        }
#endif  // LINUX_GNU

        //	Init the display and create decoder.
        if (!g_Player().Startup())
            return false;

#ifdef DO_THREAD_UPDATE
        CreateUpdateThreads();
#endif

        SetupFramerate();

        CreateHud();
        InitializeDiagnostics();
        AddCreditsHud();
        AddNetworkIndicatorHud();
        AddHelpHud();
        AddDreamStatsHud();
        AddOSDHud();

        {
            DisplayOutput::spCDisplayOutput spDisplayForCrossFade = g_Player().Display();
            const uint32_t crossFadeWidth =
                spDisplayForCrossFade ? spDisplayForCrossFade->Width() : 0;
            const uint32_t crossFadeHeight =
                spDisplayForCrossFade ? spDisplayForCrossFade->Height() : 0;
            m_spCrossFade = std::make_shared<Hud::CCrossFade>(
                crossFadeWidth, crossFadeHeight, true);
        }
        

        //	For testing...
        /*ContentDownloader::Shepherd::addMessageText(
            "Lorem ipsum dolor sit amet, consectetur adipisicing elit, sed do "
            "eiusmod tempor incididunt ut labore et dolore magna aliqua",
            180);*/

        bool internetReachable = PlatformUtils::IsInternetReachable();
        
        // Initialize network state tracking
        m_PrevNetworkUp = internetReachable;
        m_PrevWebsocketUp = false;  // Websocket not connected yet at startup
        
        if (!internetReachable)
        {
            // Show network indicator for 30 seconds at startup if network is down
            ShowNetworkIndicator(30.0, false);
            // Also show server indicator since network is down
            ShowServerIndicator(30.0);
            m_MultipleInstancesMode = true;  // set offline mode
            m_OfflineDueToNoInternetOnly = true;  // don't show Busy indicator (Net/Server are enough)
        } else if (m_MultipleInstancesMode) {
            g_Log->Info("Forcing offline mode with multiple instances");
            internetReachable = false;
        }
        //    Start downloader.
        g_Log->Info("Starting downloader...");

        g_ContentDownloader().Startup(false, m_MultipleInstancesMode ||
                                                 !internetReachable);

        // Also load our local cache
        // Grab the CacheManager
        Cache::CacheManager& cm = Cache::CacheManager::getInstance();
        cm.loadCachedMetadata();
        
        // Check disk space at startup
        g_ContentDownloader().m_gDownloader.CheckDiskSpace();
        
        // Show disk indicator for 30 seconds at startup if disk space is low
        if (g_ContentDownloader().m_gDownloader.IsDiskSpaceLow()) {
            m_DiskIndicatorEndTime = m_Timer.Time() + 30.0;
            m_PrevDiskSpaceLow = true;
        }
        
        if (m_MultipleInstancesMode) {
            g_Player().SetOfflineMode(true);
            // Show busy indicator only for actual multiple instances, not when offline due to no internet
            if (!IsPreview() && !m_OfflineDueToNoInternetOnly) {
                m_BusyIndicatorEndTime = m_Timer.Time() + 30.0;
            }
        }
        
        // call static method to fill sheep counts
        //ContentDownloader::Shepherd::GetFlockSizeMBsRecount(0);
        //ContentDownloader::Shepherd::GetFlockSizeMBsRecount(1);
        // Fullscreen hides the cursor after kCursorIdleMs without a mouse move. A move only
        // notes its time, and shows the cursor if it's hidden. One timer, armed while the
        // cursor shows, checks that time when it fires and waits out the rest if the mouse
        // moved since. Re-arming a timer on every move cost a GCD block (Mac) or a thread
        // (Linux) per event, and mice report up to 1000 a second (review M11).
        // The timer is made once: a restart mustn't free it while its dispatch is pending.
        if (!m_HideCursorDispatch)
        {
            m_HideCursorDispatch = std::make_shared<CDelayedDispatch>(
                [this]() -> void
                {
                    const int64_t idleMs = SteadyNowMs() - m_LastMouseMoveMs.load();
                    if (idleMs < kCursorIdleMs)
                    {
                        // DispatchAfter counts whole seconds: round up.
                        m_HideCursorDispatch->DispatchAfter(
                            static_cast<uint64_t>((kCursorIdleMs - idleMs + 999) / 1000));
                        return;
                    }
                    m_HideCursorArmed.store(false);
                    const auto spD = g_Player().Display();
                    // Win32: m_bFullScreen is only updated on fullscreen toggle, not when the
                    // app launches already fullscreen — use the display too. Mac: Metal display
                    // does not track m_bFullScreen on the output, so m_bFullScreen must win.
                    const bool fullscreenNow =
                        (spD && spD->IsFullscreen()) || m_bFullScreen;
                    if (fullscreenNow)
                    {
                        m_CursorHidden.store(true);
                        PlatformUtils::SetCursorHidden(true);
                    }
                });
        }
        m_LastMouseMoveMs.store(SteadyNowMs());
        if (!m_HideCursorArmed.exchange(true))
            m_HideCursorDispatch->DispatchAfter(kCursorIdleMs / 1000);
        PlatformUtils::SetOnMouseMovedCallback(
            [this](int, int) -> void
            {
                m_LastMouseMoveMs.store(SteadyNowMs());
                if (m_CursorHidden.exchange(false))
                    PlatformUtils::SetCursorHidden(false);
                if (!m_HideCursorArmed.exchange(true))
                    m_HideCursorDispatch->DispatchAfter(kCursorIdleMs / 1000);
            });

        //	And we're off.
        m_Timer.Reset();
        // Auth refresh, then the websocket connect, take a moment at startup:
        // don't flash Server meanwhile (#934).
        m_ServerIndicatorGraceEndTime = m_Timer.Time() + 10.0;
        g_Player().Start();
        m_F1F4Timer.Reset();
        m_LastCPUCheckTime = m_Timer.Time();
        RefreshFastDiagnostics(m_LastCPUCheckTime, true);
        RefreshSlowDiagnostics(m_LastCPUCheckTime, true);
        RefreshCacheDiagnostics(m_LastCPUCheckTime, true);
        return true;
    }

    //
    virtual void Shutdown()
    {
        printf("CElectricSheep::Shutdown()\n");

        // Reset cancellation flag - Startup() will set it to true if this is a restart
        s_shutdownCancelled.store(false);

        // Only use aggressive shutdown tactics when not in config mode.
        // Config mode shutdown happens when transitioning from onboarding to playback,
        // so we must not abort network or force-exit in that case.
        bool useAggressiveShutdown = !m_bConfigMode;
        
        if (useAggressiveShutdown)
        {
            // Say goodbye before arming the watchdog. Sent from
            // DeinitializeClient() at the end of shutdown, it raced the
            // watchdog's _exit() 200 ms later and was sometimes lost.
            EDreamClient::SendGoodbyeAndDisconnect();

            // Arm a force-exit watchdog to guarantee instant shutdown.
            // The watchdog checks s_shutdownCancelled before exiting, so if
            // Startup() is called (e.g., when restarting after wizard), it
            // will cancel the watchdog by setting s_shutdownCancelled = true.
            // See ForceExitProcess() for how each platform exits.
            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (s_shutdownCancelled.load()) {
                    printf("Shutdown watchdog cancelled - app is restarting\n");
                    return;
                }
                printf("Force exiting after shutdown timeout\n");
                ForceExitProcess();
            }).detach();

            // FAST EXIT: If network is unreachable, exit immediately without waiting
            g_NetworkManager->Abort();
            if (!PlatformUtils::IsInternetReachable()) {
                printf("Network unreachable - forcing immediate exit\n");
                ForceExitProcess();
            }
        }
        else
        {
            // For screensaver or config mode: still abort network operations
            // but don't force-exit, allow normal cleanup
            g_NetworkManager->Abort();
        }

#ifdef DO_THREAD_UPDATE
        DestroyUpdateThreads();
#endif

        m_spCrossFade = nullptr;
        m_StartupScreen = nullptr;
        m_spOSD = nullptr;
        m_spBufferingIndicator = nullptr;
        m_HudManager = nullptr;
        m_bPaused = false;

        if (!m_bConfigMode)
        {
            // Stop playlist manager's periodic checking thread before player shutdown
            // This must happen before Player::Stop() which joins threads
            if (g_Player().m_playlistManager) {
                g_Player().m_playlistManager->stopPeriodicChecking();
            }
            
            g_ContentDownloader().Shutdown();

            //	This stuff was never started in config mode.
            if (m_MultipleInstancesMode == false)
            {
                g_NetworkManager->Shutdown();
            }
            g_Player().Shutdown();
            g_Settings()->Shutdown();
        }
        EDreamClient::DeinitializeClient();
    }

    void SetIsFullScreen(bool _bFullScreen) { m_bFullScreen = _bFullScreen; }

    // Starts the idle cursor's 5 s from now, as a mouse move would. For a change to
    // fullscreen, so the cursor hides 5 s later even if the mouse isn't touched.
    void RestartCursorIdleTimer()
    {
        m_LastMouseMoveMs.store(SteadyNowMs());
        if (m_HideCursorDispatch && !m_HideCursorArmed.exchange(true))
            m_HideCursorDispatch->DispatchAfter(kCursorIdleMs / 1000);
    }

    bool Run()
    {
        while (true)
        {
            if (!Update())
            {
                if (auto spRenderer = g_Player().Renderer())
                    spRenderer->EndFrame();
                return false;
            }
#ifdef LINUX_GNU
            // Pace the render loop to the display rate, NOT the perceptual
            // (content) rate. Capping at m_PerceptualFPS throttled the whole
            // loop to the dream animation rate (often 2-20 fps), making motion
            // choppy and defeating frame blending. FIFO present already gates
            // on vblank; this cap is a safety net. The rate is the detected refresh
            // rate of the window's monitor (issue #749), so a 144 Hz display is no
            // longer held to 60. 0 = uncapped (let vsync pace).
            double displayFps = g_Player().GetDisplayFps();
            if (displayFps > 0.0)
                g_Player().FpsCap(displayFps);
#endif
        }

        return true;
    }

    static std::string FormatTimeDiff(uint64_t timediff, bool showseconds)
    {
        std::stringstream ss;

        //	Prettify uptime.
        uint32_t seconds = (timediff % 60);
        uint32_t minutes = (timediff / 60) % 60;
        uint32_t hours = (timediff / 3600) % 24;
        uint32_t days = uint32_t((timediff / (60 * 60 * 24)));
        const char* space = "";
        if (days > 0)
        {
            ss << days << " day" << ((days != 1) ? "s" : "") << ",";
            space = " ";
        }

        if (!showseconds)
        {
            if (days > 0)
            {
                if (hours > 0)
                    ss << space << hours << " hour"
                       << ((hours != 1) ? "s" : "");
                else if (minutes > 0)
                    ss << space << minutes << " minute"
                       << ((minutes != 1) ? "s" : "");
                else if (seconds > 0)
                    ss << space << seconds << " second"
                       << ((seconds != 1) ? "s" : "");
            }
            else
            {
                ss << space;

                if (hours > 0)
                    ss << space << std::setfill('0') << std::setw(2) << hours
                       << "h";

                ss << std::setfill('0') << std::setw(2) << minutes << "m"
                   << std::setfill('0') << std::setw(2) << seconds << "s";
            }
        }
        else
        {
            ss << space;

            if (hours > 0)
                ss << space << std::setfill('0') << std::setw(2) << hours
                   << "h";

            ss << std::setfill('0') << std::setw(2) << minutes << "m"
               << std::setfill('0') << std::setw(2) << seconds << "s";
        }

        return ss.str();
    }

    static double FrameNumberToSeconds(int64_t _frames, double _fps)
    {
        return _frames / _fps;
    }

    // Calculate total duration from maxFrameIdx (0-based last frame index)
    // Adds 1 to convert from index to frame count
    static double MaxFrameIdxToDuration(uint32_t _maxFrameIdx, double _fps)
    {
        return FrameNumberToSeconds(_maxFrameIdx + 1, _fps);
    }

    // Calculate current and total time from frame metadata
    // Returns pair of (currentTime, totalTime)
    static std::pair<double, double> CalculateTimecode(const ContentDecoder::sFrameMetadata* frameMetadata, double baseFps)
    {
        if (!frameMetadata) return {0.0, 0.0};

        double totalTime = MaxFrameIdxToDuration(frameMetadata->maxFrameIdx, baseFps);
        double currentTime = (frameMetadata->frameIdx / (double)(frameMetadata->maxFrameIdx + 1)) * totalTime;
        if (currentTime > totalTime) currentTime = totalTime;

        return {currentTime, totalTime};
    }

    static std::string FrameNumberToMinutesAndSecondsString(int64_t _frames,
                                                            float _fps)
    {
        double seconds = FrameNumberToSeconds(_frames, _fps);
        uint64_t timeDiff = (uint64_t)seconds;
        return FormatTimeDiff(timeDiff, true);
    }

    // Format time as XX:YY.ZZ (minutes:seconds.hundredths)
    // No leading 0 for minutes if <10, but YY and ZZ always have leading zeros
    static std::string FormatTimeAsMMSSHundredths(double totalSeconds)
    {
        if (totalSeconds < 0) totalSeconds = 0;

        int minutes = (int)(totalSeconds / 60.0);
        double remainingSeconds = totalSeconds - (minutes * 60.0);
        int seconds = (int)remainingSeconds;
        int hundredths = (int)((remainingSeconds - seconds) * 100.0);

        std::stringstream ss;
        if (minutes >= 10) {
            ss << minutes;
        } else if (minutes > 0) {
            ss << minutes;
        } else {
            ss << "0";
        }
        ss << ":" << std::setfill('0') << std::setw(2) << seconds
           << "." << std::setfill('0') << std::setw(2) << hundredths;

        return ss.str();
    }

    void UpdateTimecodeHUD() {
        if (!m_HudManager)
            return;

        const ContentDecoder::sClipMetadata* clipMetadata =
            g_Player().GetCurrentPlayingClipMetadata();
        const ContentDecoder::sFrameMetadata* frameMetadata =
            g_Player().GetCurrentFrameMetadata();

        if (!clipMetadata)
            return;

        double baseFps = clipMetadata->dreamData.getFps();

        double currentTime = g_Player().GetCurrentClipElapsedTime(); // fallback if no frame metadata
        double totalTime = 0.0;

        if (frameMetadata)
        {
            double fps = (frameMetadata->decodeFps > 0.0f) ? frameMetadata->decodeFps : baseFps;
            if (fps <= 0.0) fps = 1.0;

            // Reset the frame start wall time when the frame index advances.
            if (!m_HaveFrameStartTime || frameMetadata->frameIdx != m_LastFrameIdxForHud)
            {
                m_LastFrameIdxForHud = frameMetadata->frameIdx;
                m_FrameStartWallTime = m_Timer.Time();
                m_HaveFrameStartTime = true;
            }

            double frameStart = FrameNumberToSeconds(frameMetadata->frameIdx, fps);
            double frameDuration = 1.0 / fps;
            double sinceFrameStart = (m_Timer.Time() - m_FrameStartWallTime) * g_Player().GetPerceptualFPS() / fps;
            
            if (sinceFrameStart < 0.0) sinceFrameStart = 0.0;
            if (sinceFrameStart > frameDuration) sinceFrameStart = frameDuration;

            currentTime = frameStart + sinceFrameStart;
            totalTime = MaxFrameIdxToDuration(frameMetadata->maxFrameIdx, fps);
        }

        if (currentTime < 0.0) currentTime = 0.0;
        if (totalTime > 0.0 && currentTime > totalTime) currentTime = totalTime;

        std::string currentTimeStr = FormatTimeAsMMSSHundredths(currentTime);
        std::string totalTimeStr = (totalTime > 0.0)
                                       ? FormatTimeAsMMSSHundredths(totalTime)
                                       : "--:--.--";

        std::lock_guard<std::mutex> lock(m_TimecodeHudMutex);

        if (auto spStats = std::dynamic_pointer_cast<Hud::CStatsConsole>(
                m_HudManager->Get("dreamstats")))
        {
            if (auto playHead =
                    static_cast<Hud::CStringStat*>(spStats->Get("playHead")))
            {
                playHead->SetSample(
                    string_format("%s/%s", currentTimeStr.c_str(),
                                  totalTimeStr.c_str()));
            }
        }

        if (auto spCredits = std::dynamic_pointer_cast<Hud::CStatsConsole>(
                m_HudManager->Get("dreamcredits")))
        {
            if (auto creditsTime =
                    static_cast<Hud::CStringStat*>(spCredits->Get("credits-time")))
            {
                creditsTime->SetSample(
                    string_format("%s/%s", currentTimeStr.c_str(),
                                  totalTimeStr.c_str()));
            }
        }
    }


#ifdef DO_THREAD_UPDATE
    //
    virtual void CreateUpdateThreads()
    {
        int displayCnt = g_Player().GetDisplayCount();

        m_pUpdateBarrier = new boost::barrier(displayCnt + 1);

        m_pUpdateThreads = new boost::thread_group;

        for (int i = 0; i < displayCnt; i++)
        {
            boost::thread* th =
                new boost::thread(&CElectricSheep::UpdateFrameThread, this, i);
#ifdef WIN32
            SetThreadPriority((HANDLE)th->native_handle(),
                              THREAD_PRIORITY_HIGHEST);
            SetThreadPriorityBoost((HANDLE)th->native_handle(), FALSE);
#else
            struct sched_param sp;
            sp.sched_priority = sched_get_priority_max(
                SCHED_RR); // HIGH_PRIORITY_CLASS - THREAD_PRIORITY_NORMAL
            pthread_setschedparam((pthread_t)th->native_handle(), SCHED_RR,
                                  &sp);
#endif
            m_pUpdateThreads->add_thread(th);
        }
    }

    //
    virtual void DestroyUpdateThreads()
    {
        if (m_pUpdateThreads != nullptr)
        {
            m_pUpdateThreads->interrupt_all();
            m_pUpdateThreads->join_all();

            SAFE_DELETE(m_pUpdateThreads);
        }

        SAFE_DELETE(m_pUpdateBarrier);
    }
#endif


    // WIN32 only for now 
    virtual bool Update()
    {
        g_Player().BeginFrameUpdate();

        uint32_t displayCnt = g_Player().GetDisplayCount();

        bool ret = true;
        for (uint32_t i = 0; i < displayCnt; i++)
        {
            ret &= DoRealFrameUpdate(i);
            if (!ret)
                break;
        }

        g_Player().EndFrameUpdate();

        return ret;
    }

    //
    virtual bool Update(int _displayIdx)
    {
        RenderThread::Mark();
        g_Player().BeginFrameUpdate();

        bool ret = DoRealFrameUpdate(_displayIdx);

        g_Player().EndFrameUpdate();

        return ret;
    }

#ifdef DO_THREAD_UPDATE
    virtual void UpdateFrameThread(int32_t displayUnit)
    {
        try
        {
            while (true)
            {
                m_pUpdateBarrier->wait();

                DoRealFrameUpdate(displayUnit);

                m_pUpdateBarrier->wait();
            }
        }
        catch (boost::thread_interrupted const&)
        {
        }
    }
#endif
    
    void updateNextCheckTimeDisplay() {
        auto timeUntilNextCheck = g_Player().m_playlistManager->getTimeUntilNextCheck();
        int minutes = std::chrono::duration_cast<std::chrono::minutes>(timeUntilNextCheck).count();

        std::stringstream ss;
        if (minutes == 0) {
            ss << "Next playlist check in less than a minute"
            << " | (Playing video " << (g_Player().m_playlistManager->getCurrentPosition() + 1) // +1 for human-readable indexing
            << "/" << g_Player().m_playlistManager->getPlaylistSize() << ")";
        } else {
            ss << "Next playlist check in " << minutes << " minute" << (minutes != 1 ? "s" : "")
            << " | (Playing video " << (g_Player().m_playlistManager->getCurrentPosition() + 1) // +1 for human-readable indexing
            << "/" << g_Player().m_playlistManager->getPlaylistSize() << ")";
        }

        // Update the HUD with this information
        Hud::spCStatsConsole spStats = std::dynamic_pointer_cast<Hud::CStatsConsole>(m_HudManager->Get("dreamstats"));
        if (spStats) {
            auto pNextCheckStat = static_cast<Hud::CStringStat*>(spStats->Get("next_check_time"));
            if (!pNextCheckStat) {
                // If the stat doesn't exist, create it
                pNextCheckStat = new Hud::CStringStat("next_check_time", "", "");
                spStats->Add(pNextCheckStat);
            }
            pNextCheckStat->SetSample(ss.str());
        }
    }

    
// MARK: Main per frame update loop
    virtual bool DoRealFrameUpdate(uint32_t displayUnit)
    {
        // Begin/EndDisplayFrame can wait for the next drawable or for vsync
        // every frame, so with step timing on they only log when they take
        // longer than a late tick (1.5 display intervals).
        const double displayFps = g_Player().GetDisplayFps();
        const double frameWaitMinMs = displayFps > 0.0 ? 1500.0 / displayFps : 0.0;

        Base::CStepTimer beginFrameTimer("frame BeginDisplayFrame", frameWaitMinMs);
        if (!g_Player().BeginDisplayFrame(displayUnit))
            return true;
        beginFrameTimer.Stop();

        const double frameStartTime = m_Timer.Time();

        {
            // g_Player().Renderer()->BeginFrame();

            if (g_Player().Closed())
            {
                g_Log->Info("Player closed...");
                if (auto spRenderer = g_Player().Renderer())
                    spRenderer->EndFrame();
                return false;
            }

            bool drawNoSheepIntro = false;
            bool drawn = g_Player().Update(displayUnit); // , drawNoSheepIntro);

            
            if ((!EDreamClient::IsLoggedIn() && !m_MultipleInstancesMode) || !g_Player().HasStarted()) {
                drawNoSheepIntro = true;
            }
            
            // Show the startup screen whenever the player has nothing to draw yet,
            // or while it is still fading out after the player started.
            bool showStartup = !drawn || drawNoSheepIntro ||
                               (m_StartupScreen && !m_StartupScreen->IsFullyFaded());

            // One display draws the startup screen and HUD.
            const bool isOverlayDisplay = displayUnit == g_Player().OverlayDisplayUnit();
            if ((showStartup || drawn) && isOverlayDisplay)
            {
                
                if (showStartup)
                {
                    if (!m_StartupScreen)
                        m_StartupScreen = std::make_shared<Hud::CStartupScreen>(
                            Base::Math::CRect(0, 0, 1., 1.));

                    // Start fading out when player has started and we're not already fading
                    if (g_Player().HasStarted() && !m_StartupScreen->IsFadingOut()) {
                        m_StartupScreen->StartFadeOut(m_Timer.Time());
                    }

                    m_StartupScreen->Render(m_Timer.Time(), g_Player().Renderer());
                }
                
                Hud::spCStatsConsole spStats;
                Hud::CStringStat* pTmp = nullptr;
                //	Process any server messages.
                if (m_F1F4Timer.Time() > 20 * 60)
                {
                    m_F1F4Timer.Reset();
                    m_HudManager->Hide("helpmessage");
                    m_HudManager->Hide("dreamstats");
                }

                const double now = m_Timer.Time();
                RefreshFastDiagnostics(now);
                RefreshSlowDiagnostics(now);
                // Force live connectivity probes until the first websocket connection
                // so the cached "not connected" state doesn't flash the Server indicator at startup.
                if (!m_ServerFirstConnected)
                    RefreshConnectivityState(now, /*force=*/true);

                const bool dreamStatsVisible = IsHudVisible("dreamstats");
                const bool creditsVisible = IsHudVisible("dreamcredits");
                const bool needsTimecodeUpdate = dreamStatsVisible || creditsVisible;


                //	Update some stats.
                spStats =
                    std::dynamic_pointer_cast<Hud::CStatsConsole>(
                        m_HudManager->Get("dreamstats"));
                float activityLevel = 1.f;
                double realFps = 20;
                bool isStreamingCurrent = false;
                const ContentDecoder::sClipMetadata* clipMetadata =
                    g_Player().GetCurrentPlayingClipMetadata();
                double baseFps = 1;
                if (clipMetadata)
                {
                    activityLevel = clipMetadata->dreamData.activityLevel;
                    realFps = clipMetadata->decodeFps;
                    isStreamingCurrent = !(clipMetadata->dreamData.isCached());
                    baseFps = clipMetadata->dreamData.getFps();
                }

                const ContentDecoder::sFrameMetadata* frameMetadata =
                    g_Player().GetCurrentFrameMetadata();
                if (needsTimecodeUpdate)
                    UpdateTimecodeHUD();
                
                // Grab Perceptual FPS from player
                double pFPS = g_Player().GetPerceptualFPS();
                if (spStats && dreamStatsVisible) {
                m_RuntimeDiagnostics.serverStatus = g_NetworkManager->Status();
                m_RuntimeDiagnostics.downloadStatus =
                    g_ContentDownloader().m_gDownloader.GetDownloadStatus();
                updateNextCheckTimeDisplay();
                const double playbackSpeed = g_Player().GetPlaybackSpeed();
                if (isStreamingCurrent && playbackSpeed < 1.0) {
                    // Slowed to match the network (client#770): show the rate
                    // frames actually advance, and say why.
                    ((Hud::CStringStat*)spStats->Get("decodefps"))
                        ->SetSample(string_format(
                            " %.2f fps (streaming, slowed to %.0f%%)",
                            realFps * playbackSpeed, playbackSpeed * 100.0));
                }
                else if (isStreamingCurrent) {
                    ((Hud::CStringStat*)spStats->Get("decodefps"))
                        ->SetSample(
                            string_format(" %.2f fps (streaming)", realFps));
                }
                else
                {
                    ((Hud::CStringStat*)spStats->Get("decodefps"))
                        ->SetSample(string_format(" %.2f fps", realFps));
                }
                ((Hud::CStringStat*)spStats->Get("perceptualfps"))
                    ->SetSample(string_format(" %.2f fps", pFPS));
                ((Hud::CStringStat*)spStats->Get("activityLevel"))
                    ->SetSample(string_format(" %.2f", activityLevel));
                ((Hud::CIntCounter*)spStats->Get("displayfps"))->AddSample(1);

                // Update playlist info
                static std::string lastPlaylistUUID = "";
                static size_t prevPosition = -1;
                static size_t trackedCurrentPosition = -1;

                std::string playlistUUID = g_Player().GetPlaylistManager().getPlaylistUUID();
                size_t currentPosition = g_Player().GetPlaylistManager().getCurrentPosition();
                size_t playlistSize = g_Player().GetPlaylistManager().getPlaylistSize();
                std::string dreamUUID = g_Player().GetPlaylistManager().getCurrentDreamUUID();
                if (dreamUUID.empty()) {
                    dreamUUID = "None";
                }
                PlaybackMode mode = g_Player().GetPlaylistManager().getPlaybackMode();

                // If playlist changed, reset prev to -1
                if (playlistUUID != lastPlaylistUUID) {
                    prevPosition = -1;
                    lastPlaylistUUID = playlistUUID;
                    trackedCurrentPosition = currentPosition;
                }
                // If position changed (and not in Repeat mode), update prev to the old current
                else if (currentPosition != trackedCurrentPosition && mode != PlaybackMode::Repeat) {
                    prevPosition = trackedCurrentPosition;
                    trackedCurrentPosition = currentPosition;
                }

                ((Hud::CStringStat*)spStats->Get("currentplaylist"))
                    ->SetSample(playlistUUID.empty() ? "None" : playlistUUID);
                ((Hud::CStringStat*)spStats->Get("playlistposition"))
                    ->SetSample(string_format("%s [%zu/%zu] prev:%zu", dreamUUID.c_str(), currentPosition, playlistSize, prevPosition));

                // Update playback mode display
                ((Hud::CStringStat*)spStats->Get("playbackmode"))
                    ->SetSample(to_string(mode));
                }

                // Update OSD
                m_spOSD->SetFPS(pFPS);

                // Buffering and preloading checks
                bool isBuffering = g_Player().IsAnyClipBuffering();

                // Lower-right moon while the picture is stalled waiting for
                // video: the clip on screen ran dry (streaming, or a slow disk
                // for a cached one), or it ended and the next clip isn't ready.
                // A cached clip's initial fill (a seek can take ~2 s) is left
                // to the kAwaitLocalGrace path below. Preloading ahead of a
                // transition is not a stall; it is reported on the F2 overlay.
                bool awaitingContent = false;
                if (m_AwaitContentDeadline > 0.0) {
                    if (g_Player().GetContentSettledCount() != m_AwaitContentBaseline ||
                        m_Timer.Time() >= m_AwaitContentDeadline)
                        m_AwaitContentDeadline = 0.0;
                    else
                        awaitingContent = !g_Player().IsIncomingClipLocal() ||
                                          m_Timer.Time() - m_AwaitContentStart >= kAwaitLocalGrace;
                }
                // Opening the first clip often buffers for most of a second,
                // which isn't worth a moon (#934).
                const bool inMoonStartupGrace = m_Timer.Time() < kMoonStartupGrace;
                if (m_spBufferingIndicator)
                    m_spBufferingIndicator->SetStalled(
                        ((isStreamingCurrent && isBuffering) ||
                         g_Player().IsCurrentClipRebuffering() ||
                         g_Player().IsStalledAtTransition() ||
                         g_Player().IsPlaybackSlowed()) &&
                            !IsPreview() && !inMoonStartupGrace,
                        awaitingContent && !IsPreview() && !inMoonStartupGrace);

                // Simple pause/unpause logic - any buffering means pause
                if (isBuffering && !g_Player().IsPausedForBuffering()) {
                    g_Log->Info("Pausing for buffering");
                    g_Player().SetPausedForBuffering(true);
                    if (!g_Player().IsPaused()) {
                        g_Player().SetPaused(true);
                    }
                } else if (!isBuffering && g_Player().IsPausedForBuffering()) {
                    g_Log->Info("Buffering complete, unpausing");
                    g_Player().SetPausedForBuffering(false);
                    if (!g_Player().IsPaused() || !g_Player().IsUserPaused()) {
                        g_Player().SetPaused(false);
                    }
                }
                
                // Update credits
                spStats = std::dynamic_pointer_cast<Hud::CStatsConsole>(
                    m_HudManager->Get("dreamcredits"));

                // Update status indicators with dynamic colors (always update, not conditional on metadata)
                bool internetConnected = m_RuntimeDiagnostics.internetConnected;
                bool wsConnected = m_RuntimeDiagnostics.websocketConnected;
                
                // Detect network state transitions for standalone indicator
                bool netWentDown = m_PrevNetworkUp && !internetConnected;
                bool netWentUp = !m_PrevNetworkUp && internetConnected;
                bool serverWentDown = m_PrevWebsocketUp && !wsConnected;
                bool serverWentUp = !m_PrevWebsocketUp && wsConnected;

                // At startup the websocket opens only after the first auth
                // refresh, a moment after the HUD is first drawn (#934). Hide
                // Server until it first connects, for up to the grace period,
                // unless the network is down: then Net and Server show at once.
                // Signed out, the websocket is never opened, so it says nothing
                // about the server: show Sign in instead of Server (#969), for
                // 30 s from the moment the user is found signed out, like the
                // other indicators. Busy mode never signs in; Busy covers it.
                const bool signedOut = IsSignedOut();
                if (signedOut && !m_PrevSignedOut) {
                    m_SignInIndicatorEndTime = m_Timer.Time() + 30.0;
                } else if (!signedOut && m_PrevSignedOut) {
                    m_SignInIndicatorEndTime = 0.0;
                    // Just signed in: the websocket opens a moment later.
                    m_ServerIndicatorGraceEndTime = m_Timer.Time() + 10.0;
                }
                m_PrevSignedOut = signedOut;
                if (m_SignInIndicatorEndTime > 0.0 && m_Timer.Time() >= m_SignInIndicatorEndTime) {
                    m_SignInIndicatorEndTime = 0.0;
                }
                // Server's slot reads Sign in whenever signed out (Server is off then).
                const bool signInLabel = signedOut && !m_MultipleInstancesMode;
                const bool signInNeeded = signInLabel && m_SignInIndicatorEndTime > 0.0 && !IsPreview();

                bool inInitialConnectWindow =
                    !m_ServerFirstConnected && !wsConnected && internetConnected &&
                    (m_Timer.Time() < m_ServerIndicatorGraceEndTime);

                // Handle Net transitions. A drop shows red only once it has lasted
                // kNetIndicatorDelay, then for 30 s; green on recovery only if red showed (#1050).
                const double nowIndicators = m_Timer.Time();
                if (netWentDown) {
                    m_NetDownSince = nowIndicators;
                } else if (netWentUp) {
                    if (m_NetDownSince > 0.0)
                        g_Log->Info("Network back after %.1f s%s", nowIndicators - m_NetDownSince,
                                    m_NetworkWasDown ? "" : ": too short for the Network indicator");
                    m_NetDownSince = 0.0;
                    if (m_NetworkWasDown) {
                        ShowNetworkIndicator(5.0, true);  // Green recovery
                        m_NetworkWasDown = false;
                    }
                } else if (m_NetDownSince > 0.0 && !m_NetworkWasDown &&
                           nowIndicators - m_NetDownSince >= kNetIndicatorDelay) {
                    g_Log->Info("Network indicator shown: the network has been down for %.0f s",
                                nowIndicators - m_NetDownSince);
                    m_NetworkWasDown = true;
                    ShowNetworkIndicator(30.0, false);
                }
                
                // Handle Server transitions, the same way with kServerIndicatorDelay.
                if (signedOut) {
                    // Signing out closes the websocket: not a server problem.
                    HideServerIndicator();
                    m_ServerWasDown = false;
                    m_ServerDownSince = 0.0;
                } else if (serverWentDown) {
                    // Before the first connection, the grace period below covers it.
                    if (m_ServerFirstConnected)
                        m_ServerDownSince = nowIndicators;
                } else if (serverWentUp) {
                    if (m_ServerDownSince > 0.0)
                        g_Log->Info("Server connection back after %.1f s%s",
                                    nowIndicators - m_ServerDownSince,
                                    m_ServerWasDown ? "" : ": too short for the Server indicator");
                    m_ServerDownSince = 0.0;
                    // Only show green recovery if this is NOT the first connection
                    if (m_ServerFirstConnected && m_ServerWasDown) {
                        ShowServerIndicator(5.0);  // Brief show on recovery
                    } else {
                        // First connection - hide any initial failure indicator
                        HideServerIndicator();
                    }
                    m_ServerWasDown = false;
                    m_ServerFirstConnected = true;  // Mark that we've connected at least once
                } else if (m_ServerDownSince > 0.0 && !m_ServerWasDown &&
                           nowIndicators - m_ServerDownSince >= kServerIndicatorDelay) {
                    g_Log->Info("Server indicator shown: the server connection has been down for %.0f s",
                                nowIndicators - m_ServerDownSince);
                    m_ServerWasDown = true;
                    ShowServerIndicator(30.0);
                } else if (!m_ServerFirstConnected && !wsConnected && !m_ServerInitialIndicatorShown &&
                           !inInitialConnectWindow) {
                    // No connection by the end of the grace period - show indicator once
                    ShowServerIndicator(30.0);
                    m_ServerInitialIndicatorShown = true;
                }
                
                // Update previous state for next frame
                m_PrevNetworkUp = internetConnected;
                m_PrevWebsocketUp = wsConnected;
                
                // Check if network indicator timer has expired
                if (m_NetworkIndicatorEndTime > 0.0 && m_Timer.Time() >= m_NetworkIndicatorEndTime) {
                    HideNetworkIndicator();
                }
                
                // Check if server indicator timer has expired
                if (m_ServerIndicatorEndTime > 0.0 && m_Timer.Time() >= m_ServerIndicatorEndTime) {
                    HideServerIndicator();
                }

                // Check if update is available and detect transitions
                bool updateAvailableForIndicator = m_RuntimeDiagnostics.updateAvailable;

                // Detect update availability transition (from not available to available)
                if (updateAvailableForIndicator && !m_PrevUpdateAvailable) {
                    // Update just became available - show indicator for 30 seconds
                    ShowUpdateIndicator(30.0);
                }
                m_PrevUpdateAvailable = updateAvailableForIndicator;

                // Check if update indicator timer has expired
                if (m_UpdateIndicatorEndTime > 0.0 && m_Timer.Time() >= m_UpdateIndicatorEndTime) {
                    HideUpdateIndicator();
                }

                // Check disk space and detect transitions
                bool diskSpaceLow = m_RuntimeDiagnostics.diskSpaceLow;
                if (diskSpaceLow && !m_PrevDiskSpaceLow) {
                    // Disk space just became low - show indicator for 30 seconds
                    m_DiskIndicatorEndTime = m_Timer.Time() + 30.0;
                }
                m_PrevDiskSpaceLow = diskSpaceLow;

                // Check if disk indicator timer has expired
                if (m_DiskIndicatorEndTime > 0.0 && m_Timer.Time() >= m_DiskIndicatorEndTime) {
                    m_DiskIndicatorEndTime = 0.0;
                }

                // Check if busy indicator timer has expired
                if (m_BusyIndicatorEndTime > 0.0 && m_Timer.Time() >= m_BusyIndicatorEndTime) {
                    m_BusyIndicatorEndTime = 0.0;
                }

                // Show standalone indicator HUD only when credits overlay is hidden
                // and any indicator timer is active (hide all in preview mode)
                // 30 s when it starts, or for as long as it lasts if nothing can play.
                bool showDisk = (m_DiskIndicatorEndTime > 0.0 ||
                                 (diskSpaceLow && !g_Player().HasStarted())) && !IsPreview();
                bool showBusy = m_BusyIndicatorEndTime > 0.0 && !IsPreview();
                bool showNet = m_NetworkIndicatorEndTime > 0.0 && !IsPreview();
                // Sign in takes Server's slot: the two never show together.
                bool showServer = signInNeeded ||
                    (m_ServerIndicatorEndTime > 0.0 && !IsPreview() && !inInitialConnectWindow);
                bool showUpdate = m_UpdateIndicatorEndTime > 0.0;
                const char* serverSlotLabel = signInLabel ? " Sign in" : " Server";

                bool shouldShowIndicatorHUD = !creditsVisible &&
                                              (showDisk || showBusy || showNet || showServer || showUpdate);
                
                // Calculate dynamic spacing based on which indicators will be shown AFTER each one
                // Order (left to right): Disk -> Busy -> Net -> Server -> Update
                // Each indicator width (including dot and space): Disk=12, Already open=26, Network=19, Server=17, Sign in=16, Update=16
                const int WIDTH_DISK = 12;     // "● Disk"
                const int WIDTH_BUSY = 26;    // "● Already open"
                const int WIDTH_NET = 19;     // "● Network" (18.4 spaces in Lato)
                const int WIDTH_SERVER = signInLabel ? 16 : 17;  // "● Sign in" or "● Server"
                const int WIDTH_UPDATE = 16;  // "● Update"
                const int GAP = 2;           // gap between indicators
                
                // Disk needs spacing for: Busy (if shown) + Net (if shown) + Server (if shown) + Update (if shown)
                int spacesForDiskIndicator = (showBusy ? WIDTH_BUSY + GAP : 0) + (showNet ? WIDTH_NET + GAP : 0) + (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                // Busy needs spacing for: Net (if shown) + Server (if shown) + Update (if shown)
                int spacesForBusyIndicator = (showNet ? WIDTH_NET + GAP : 0) + (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                // Net needs spacing for: Server (if shown) + Update (if shown)
                int spacesForNetIndicator = (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                // Server needs spacing for: Update (if shown)
                int spacesForServerIndicator = (showUpdate ? WIDTH_UPDATE + GAP : 0);
                // Update needs spacing for: nothing
                int spacesForUpdateIndicator = 0;
                
                // Update network indicator content
                if (auto spNetIndicator = std::dynamic_pointer_cast<Hud::CStatsConsole>(
                        m_HudManager->Get("network-indicator")))
                {
                    if (shouldShowIndicatorHUD)
                    {
                        // Make sure the HUD is visible
                        spNetIndicator->Visible(true);
                        
                        // Placeholder rows are already set with transparent color in AddNetworkIndicatorHud()
                        
                        // Disk indicator - show when timer is active
                        if (showDisk) {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-dsk"))
                                ->SetSample(std::string(HudIndicatorBulletUtf8()) + " " + m_RuntimeDiagnostics.diskIndicatorText +
                                    std::string(spacesForDiskIndicator, ' '));
                            spNetIndicator->SetColor("net-indicator-dsk", Base::Math::CVector4(1, 0, 0, 1));  // Red
                        } else {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-dsk"))
                                ->SetSample("");
                        }
                        
                        // Busy indicator - show when timer is active
                        if (showBusy) {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-busy"))
                                ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Already open" +
                                    std::string(spacesForBusyIndicator, ' '));
                            spNetIndicator->SetColor("net-indicator-busy", Base::Math::CVector4(1, 0, 0, 1));  // Red
                        } else {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-busy"))
                                ->SetSample("");
                        }
                        
                        // Net indicator - show when timer is active
                        if (showNet)
                        {
                            Base::Math::CVector4 netColor = m_NetworkIndicatorShowGreen ? 
                                Base::Math::CVector4(0, 1, 0, 1) : 
                                (internetConnected ? Base::Math::CVector4(0, 1, 0, 1) : Base::Math::CVector4(1, 0, 0, 1));
                            
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-net"))
                                ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Network" +
                                    std::string(spacesForNetIndicator, ' '));
                            spNetIndicator->SetColor("net-indicator-net", netColor);
                        }
                        else
                        {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-net"))
                                ->SetSample("");
                        }
                        
                        // Server indicator - show when timer is active; Sign in while signed out
                        if (showServer)
                        {
                            Base::Math::CVector4 serverColor = (wsConnected && !signInLabel) ?
                                Base::Math::CVector4(0, 1, 0, 1) : Base::Math::CVector4(1, 0, 0, 1);

                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-server"))
                                ->SetSample(std::string(HudIndicatorBulletUtf8()) + serverSlotLabel +
                                    std::string(spacesForServerIndicator, ' '));
                            spNetIndicator->SetColor("net-indicator-server", serverColor);
                        }
                        else
                        {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-server"))
                                ->SetSample("");
                        }
                        
                        // Update indicator - show only when timer is active
                        if (m_UpdateIndicatorEndTime > 0.0) {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-upd"))
                                ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Update");
                            spNetIndicator->SetColor("net-indicator-upd", Base::Math::CVector4(1, 1, 0, 1));  // Yellow
                        } else {
                            ((Hud::CStringStat*)spNetIndicator->Get("net-indicator-upd"))
                                ->SetSample("");
                        }
                    }
                    else
                    {
                        // Hide the indicator HUD when not needed
                        spNetIndicator->Visible(false);
                    }
                }

                if (spStats && creditsVisible)
                {
                    // Disk space indicator - only show when disk space is low (hide all in preview mode)
                    bool diskSpaceLow = m_RuntimeDiagnostics.diskSpaceLow;
                    bool updateAvailable = m_RuntimeDiagnostics.updateAvailable;

                    bool showDisk = diskSpaceLow && !IsPreview();
                    showBusy = m_MultipleInstancesMode && !m_OfflineDueToNoInternetOnly && !IsPreview();
                    showNet = !internetConnected && !IsPreview();
                    // As long as it lasts here, as Net and Server do.
                    showServer = (signInLabel && !IsPreview()) ||
                        (!signedOut && !wsConnected && !IsPreview() && !inInitialConnectWindow);
                    showUpdate = updateAvailable;

                    // Disk needs spacing for: Busy (if shown) + Net (if shown) + Server (if shown) + Update (if shown)
                    int spacesForDiskIndicator = (showBusy ? WIDTH_BUSY + GAP : 0) + (showNet ? WIDTH_NET + GAP : 0) + (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                    // Busy needs spacing for: Net (if shown) + Server (if shown) + Update (if shown)
                    spacesForBusyIndicator = (showNet ? WIDTH_NET + GAP : 0) + (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                    // Net needs spacing for: Server (if shown) + Update (if shown)
                    spacesForNetIndicator = (showServer ? WIDTH_SERVER + GAP : 0) + (showUpdate ? WIDTH_UPDATE + GAP : 0);
                    // Server needs spacing for: Update (if shown)
                    spacesForServerIndicator = (showUpdate ? WIDTH_UPDATE + GAP : 0);
                    // Update needs spacing for: nothing
                    spacesForUpdateIndicator = 0;

                    // Busy indicator - show when in offline/multiple instances mode
                    if (showBusy) {
                        ((Hud::CStringStat*)spStats->Get("credits-busy"))
                            ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Already open" +
                                    std::string(spacesForBusyIndicator, ' '));
                        spStats->SetColor("credits-busy", Base::Math::CVector4(1, 0, 0, 1));  // Red
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-busy"))
                            ->SetSample("");  // Hide when not in busy mode
                    }

                    // Net and Server indicators - only show in credits overlay when there's a problem (red)
                    if (showNet) {
                        ((Hud::CStringStat*)spStats->Get("credits-net"))
                            ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Network" +
                                    std::string(spacesForNetIndicator, ' '));
                        spStats->SetColor("credits-net", Base::Math::CVector4(1, 0, 0, 1));  // Red
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-net"))
                            ->SetSample("");  // Hide when connected
                    }

                    if (showServer) {
                        ((Hud::CStringStat*)spStats->Get("credits-server"))
                            ->SetSample(std::string(HudIndicatorBulletUtf8()) + serverSlotLabel +
                                    std::string(spacesForServerIndicator, ' '));
                        spStats->SetColor("credits-server", Base::Math::CVector4(1, 0, 0, 1));  // Red
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-server"))
                            ->SetSample("");  // Hide when connected
                    }
                    
                    if (showDisk) {
                        // Disk indicator with spacing (Update indicator may follow)
                        ((Hud::CStringStat*)spStats->Get("credits-dsk"))
                            ->SetSample(std::string(HudIndicatorBulletUtf8()) + " " + m_RuntimeDiagnostics.diskIndicatorText +
                                    std::string(spacesForDiskIndicator, ' '));
                        spStats->SetColor("credits-dsk", Base::Math::CVector4(1, 0, 0, 1));  // Red when low
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-dsk"))
                            ->SetSample("");  // Hide when disk space is OK
                    }

                    // Update available indicator - yellow, always leftmost when shown
                    if (showUpdate) {
                        ((Hud::CStringStat*)spStats->Get("credits-upd"))
                            ->SetSample(std::string(HudIndicatorBulletUtf8()) + " Update" +
                                    std::string(spacesForUpdateIndicator, ' '));
                        spStats->SetColor("credits-upd", Base::Math::CVector4(1, 1, 0, 1));  // Yellow
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-upd"))
                            ->SetSample("");  // Hide when no update available
                    }
                }

                if (clipMetadata && spStats && creditsVisible)
                {
                    // Set left-aligned title and right-aligned time info
                    ((Hud::CStringStat*)spStats->Get("credits-title"))
                        ->SetSample(string_format("title: %s", clipMetadata->dreamData.name.c_str()));

                    // Set track position right-aligned on title row
                    {
                        size_t pos = g_Player().GetPlaylistManager().getCurrentPosition();
                        size_t total = g_Player().GetPlaylistManager().getPlaylistSize();
                        ((Hud::CStringStat*)spStats->Get("credits-track"))
                            ->SetSample(string_format("%zu/%zu", pos + 1, total));
                    }

                    // Set left-aligned artist and right-aligned fps info
                    ((Hud::CStringStat*)spStats->Get("credits-artist"))
                        ->SetSample(string_format("artist: %s", clipMetadata->dreamData.artist.c_str()));
                    ((Hud::CStringStat*)spStats->Get("credits-fps"))
                        ->SetSample(string_format("%.2f fps", pFPS));

                    // Set playlist name
                    ((Hud::CStringStat*)spStats->Get("credits-playlist"))
                        ->SetSample(string_format("playlist: %s", g_Player().GetPlaylistName().c_str()));

                    // Set mode on separate line
                    PlaybackMode creditsMode = g_Player().GetPlaylistManager().getPlaybackMode();
                    auto& pm = g_Player().GetPlaylistManager();
                    int loopIter = pm.getLoopIterations();
                    int loopCount = pm.getCurrentLoopCount();
                    // Only show loop indicator if the playing clip matches the playlist position
                    // (they can be out of sync briefly during seamless transitions)
                    bool clipMatchesPlaylist = clipMetadata->dreamData.uuid == pm.getCurrentDreamUUID();
                    if (loopIter > 0 && loopCount > 0 && clipMatchesPlaylist) {
                        ((Hud::CStringStat*)spStats->Get("credits-mode"))
                            ->SetSample(string_format("mode: %s, loop %d/%d", to_string(creditsMode), loopCount, loopIter));
                    } else {
                        ((Hud::CStringStat*)spStats->Get("credits-mode"))
                            ->SetSample(string_format("mode: %s", to_string(creditsMode)));
                    }
                }
                
                //	Serverstats.
                spStats = std::dynamic_pointer_cast<Hud::CStatsConsole>(
                    m_HudManager->Get("dreamstats"));
                if (spStats && dreamStatsVisible) {
                //    Prettify uptime.
                uint64_t uptime = (uint64_t)m_Timer.Time();

                ((Hud::CStringStat*)spStats->Get("uptime"))
                    ->SetSample(FormatTimeDiff(uptime, true));
                // Update CPU usage display (percentage of total CPU capacity)
                if (m_RuntimeDiagnostics.cpuUsageES >= 0)
                {
                    ((Hud::CStringStat*)spStats->Get("zzacpu"))
                        ->SetSample(string_format("%i%% app, %i%% total (%d cores)", 
                                                  m_RuntimeDiagnostics.cpuUsageES,
                                                  m_RuntimeDiagnostics.cpuUsageTotal,
                                                  m_RuntimeDiagnostics.numCores));
                    EDreamClient::SetCPUUsage(m_RuntimeDiagnostics.cpuUsageES);
                }
                
                // Update GPU usage display (Metal frame time + system GPU %)
                {
                    float gpuMs = m_RuntimeDiagnostics.gpuFrameTimeMs;
                    float gpuPct = m_RuntimeDiagnostics.gpuUtilization;
                    std::string sysGpu =
                        (m_RuntimeDiagnostics.gpuUsage >= 0)
                            ? string_format(", %i%%", m_RuntimeDiagnostics.gpuUsage)
                            : "";
                    if (gpuMs >= 0)
                        ((Hud::CStringStat*)spStats->Get("zzagpu2"))
                            ->SetSample(string_format("%.2fms%s",
                                gpuMs, sysGpu.c_str()));
                    else
                        ((Hud::CStringStat*)spStats->Get("zzagpu2"))
                            ->SetSample("n/a");
                }

                Cache::CacheManager& cm = Cache::CacheManager::getInstance();
                // Make sure the cache is primed before using those
                RefreshCacheDiagnostics(now, false);
                if (m_RuntimeDiagnostics.cachePrimed) {
                    std::stringstream tmpstr;
                    std::stringstream stream;
                    stream << std::fixed << std::setprecision(1)
                           << m_RuntimeDiagnostics.cacheSizeGB;

                    tmpstr << m_RuntimeDiagnostics.cachedDreamCount << " dream"
                    << (m_RuntimeDiagnostics.cachedDreamCount > 1 ? "s" : "")
                    << ", " << stream.str() << " GB";
                    ((Hud::CStringStat*)spStats->Get("all"))
                    ->SetSample(tmpstr.str());
                }
                
                pTmp =
                    (Hud::CStringStat*)spStats->Get("transfers");
                if (pTmp)
                {
                    // One block for downloads: the active transfers if any,
                    // otherwise the background downloader's status (searching,
                    // requesting a link, all cached, ...). Padded to two lines,
                    // the height of one transfer, so the HUD doesn't jump.
                    std::string text = m_RuntimeDiagnostics.serverStatus;
                    if (text.empty())
                        text = g_ContentDownloader().m_gDownloader.IsRunning()
                                   ? m_RuntimeDiagnostics.downloadStatus
                                   : m_DownloaderIdleText;
                    if (text.find('\n') == std::string::npos)
                        text += text.empty() ? " \n " : "\n ";
                    pTmp->SetSample(text);
                }

                // Fetching and decoding the next dream ahead of its transition.
                // Normal, not a stall (stalls show the lower-right moon).
                pTmp = (Hud::CStringStat*)spStats->Get("preloading");
                if (pTmp)
                    pTmp->SetSample(g_Player().IsPreloading() ? "Preloading the next dream" : "");

                pTmp = (Hud::CStringStat*)spStats->Get("loginstatus");
                if (pTmp)
                {
                    bool visible = true;

                    if (EDreamClient::IsLoggedIn())
                    {
                        std::string email = g_Settings()->Get("settings.generator.nickname", std::string(""));
                        std::stringstream loginstatusstr;
                        loginstatusstr
                        << "Signed in as " << email << "\nRemaining quota: " << cm.getRemainingQuotaAsString();
                        
                        pTmp->SetSample(loginstatusstr.str());
                    }
                    else
                    {
                        if (m_MultipleInstancesMode) {
                            pTmp->SetSample("Already open, please close the other copy of infinidream");
                        } else {
                            pTmp->SetSample("Not signed in");
                        }
                    }
                    pTmp->Visible(visible);
                }


                } // if (spStats) - dreamstats

                //	Finally render hud.
                const double hudStartTime = m_Timer.Time();
#if (defined(MAC) && !defined(SCREEN_SAVER)) || defined(WIN32)
                // Publish Syphon/Spout from the video pass before OSD/icon quads
                // are drawn into the framebuffer (local HUD overlays are not
                // included in the external feed).
                if (displayUnit == 0)
                {
                    if (auto spRenderer = g_Player().Renderer())
                        spRenderer->CaptureExternalOutputBeforeOverlay();
                }
#endif
                {
#if defined(WIN32)
                    // Take the D3D11 context lock once for the whole HUD. Each quad
                    // takes it again (recursive, so then for free); otherwise the
                    // OSD's quads each wait behind the hardware decoder, which
                    // shares the lock, and the OSD can cost more than a frame at
                    // high playback speeds.
                    std::unique_lock<std::recursive_mutex> d3dLock(
                        GetD3D11ImmediateContextMutex(), std::defer_lock);
                    if (m_HudManager->AnyNeedsRender())
                    {
                        Base::CStepTimer lockTimer("frame HUD context lock wait");
                        d3dLock.lock();
                    }
#endif
                    Base::CStepTimer timer("frame HUD Render");
                    m_HudManager->Render(g_Player().Renderer());
                }
                MaybeLogFramePerf(m_Timer.Time(), frameStartTime, hudStartTime);

                //	Update display events.
                if (auto spDisplay = g_Player().Display())
                    spDisplay->Update();
            }

            bool frameDrawn = drawn;
            if (isOverlayDisplay && (showStartup || drawn))
                frameDrawn = true;

            Base::CStepTimer endFrameTimer("frame EndDisplayFrame", frameWaitMinMs);
            g_Player().EndDisplayFrame(displayUnit, frameDrawn);
        }

        return true;
    }

    enum eClientCommand
    {
        CLIENT_COMMAND_LIKE,
        CLIENT_COMMAND_DISLIKE,
        CLIENT_COMMAND_REPORT,
        CLIENT_COMMAND_PREVIOUS,
        CLIENT_COMMAND_NEXT,
        CLIENT_COMMAND_REPEAT,
        CLIENT_COMMAND_SHUFFLE,
        CLIENT_COMMAND_PLAYBACK_SLOWER,
        CLIENT_COMMAND_PLAYBACK_FASTER,
        CLIENT_COMMAND_F1,
        CLIENT_COMMAND_F2,
        CLIENT_COMMAND_SKIP_FW,
        CLIENT_COMMAND_SKIP_BW,
        CLIENT_COMMAND_PAUSE,
        CLIENT_COMMAND_CREDIT,
        CLIENT_COMMAND_WEBPAGE,
        CLIENT_COMMAND_BRIGHTNESS_UP,
        CLIENT_COMMAND_BRIGHTNESS_DOWN,
        CLIENT_COMMAND_SPEED_1,
        CLIENT_COMMAND_SPEED_2,
        CLIENT_COMMAND_SPEED_3,
        CLIENT_COMMAND_SPEED_4,
        CLIENT_COMMAND_SPEED_5,
        CLIENT_COMMAND_SPEED_6,
        CLIENT_COMMAND_SPEED_7,
        CLIENT_COMMAND_SPEED_8,
        CLIENT_COMMAND_SPEED_9,
        CLIENT_COMMAND_RESET_PLAYLIST,
        // Server asked to play a dream / playlist: show feedback (client#474).
        // The play itself goes through the player's own queue.
        CLIENT_COMMAND_PLAY_DREAM_RECEIVED,
        CLIENT_COMMAND_PLAY_PLAYLIST_RECEIVED
    };

    // A command asked for new content (next, previous, jump, play dream or
    // playlist). Show the buffering moon until the player reports the change
    // has settled: the new clip starts to fade in, or the change was given up.
    // The deadline is a backstop for a failure path that doesn't report.
    static constexpr double kAwaitContentTimeout = 30.0;
    // A seek into a cached dream can take ~2 s to decode up to the target
    // frame, so the moon waits this long before counting a local load as slow.
    static constexpr double kAwaitLocalGrace = 1.5;
    // No moon for this long after startup, while the first clip opens (#934).
    static constexpr double kMoonStartupGrace = 5.0;
    void BeginAwaitingContent()
    {
        m_AwaitContentBaseline = g_Player().GetContentSettledCount();
        m_AwaitContentStart = m_Timer.Time();
        m_AwaitContentDeadline = m_AwaitContentStart + kAwaitContentTimeout;
    }

    void popOSD(Hud::OSDType type) {
        if (type == Hud::Brightness) {
            m_spOSD->SetBrightness(m_Brightness);
        }
        m_spOSD->SetType(type);

        m_HudManager->Add("osd-common", m_spOSD, 1);
    }
    
    // Thread-safe: enqueue a command to be executed on the main/render thread.
    // Call this from background threads (e.g. WebSocket) instead of ExecuteCommand.
    void EnqueueCommand(eClientCommand _command)
    {
        std::lock_guard<std::mutex> lock(m_CommandQueueMutex);
        m_CommandQueue.push(static_cast<int>(_command));
    }

    // Process any queued remote-control commands (called on the main thread).
    void ProcessCommandQueue()
    {
        std::lock_guard<std::mutex> lock(m_CommandQueueMutex);
        while (!m_CommandQueue.empty())
        {
            int cmd = m_CommandQueue.front();
            m_CommandQueue.pop();
            ExecuteCommand(static_cast<eClientCommand>(cmd));
        }
    }

    virtual bool ExecuteCommand(eClientCommand _command)
    {
        g_Log->Info("ExecuteCommand called with command: %d", (int)_command);

        static const float voteDelaySeconds = 1;
        const ContentDecoder::sClipMetadata* data =
            g_Player().GetCurrentPlayingClipMetadata();

        std::string currentDreamUUID;
        if (data != nullptr) {
            currentDreamUUID = data->dreamData.uuid;
        }

        if ((int)_command && (int)_command != 5 && (int)_command != 6)
            m_StatsCodeCounter = 0;
        switch (_command)
        {
            case CLIENT_COMMAND_LIKE:
                if (m_StatsCodeCounter == 4)
                {
                    m_HudManager->Toggle("dreamstats");
                    m_StatsCodeCounter = 0;
                    return true;
                }
                if (data != nullptr) {
                    CheckNetworkForUserAction();  // Show indicator for 5s if network down
                    EDreamClient::Like(data->dreamData.uuid);
                    popOSD(Hud::Like);
                }
                return true;
            case CLIENT_COMMAND_DISLIKE:
                if (data != nullptr) {
                    CheckNetworkForUserAction();  // Show indicator for 5s if network down
                    EDreamClient::Dislike(data->dreamData.uuid);
                    
                    if (g_Settings()->Get("settings.content.negvotedeletes", true))
                    {
                        // g_Player().Stop();
                        g_Player().MarkForDeletion(currentDreamUUID);
                        if (g_Player().m_playlistManager) {
                            g_Player().m_playlistManager->removeCurrentDream();
                        }
                        g_Player().SkipToNext("dislike");
                        m_spCrossFade->Reset();
                        m_HudManager->Add("fade", m_spCrossFade, 1);
                    } else {
                        g_Player().SkipToNext("dislike");
                        m_spCrossFade->Reset();
                        m_HudManager->Add("fade", m_spCrossFade, 1);
                    }

                    popOSD(Hud::Dislike);
                }

                return true;
                //    Repeat current sheep
            case CLIENT_COMMAND_REPORT:
                if (data != nullptr) {
                    CheckNetworkForUserAction();  // Show indicator for 5s if network down
                    EDreamClient::Report(data->dreamData.uuid);
                    popOSD(Hud::Report);
                }
                return true;
            case CLIENT_COMMAND_PREVIOUS:
                popOSD(Hud::Previous);
                BeginAwaitingContent();

                g_Player().ReturnToPrevious();
                EDreamClient::SendStateUpdate();
                return true;
                    
                // Speed
            case CLIENT_COMMAND_SPEED_1:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(1));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_2:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(2));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_3:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(3));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_4:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(4));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_5:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(5));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_6:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(6));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_7:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(7));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_8:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(8));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SPEED_9:
                popOSD(Hud::Speed);
                g_Player().SetPerceptualFPS(SpeedToPerceptualFPS(9));
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_PLAY_DREAM_RECEIVED:
                popOSD(Hud::Play);
                BeginAwaitingContent();
                return true;
            case CLIENT_COMMAND_PLAY_PLAYLIST_RECEIVED:
                popOSD(Hud::PlayPlaylist);
                BeginAwaitingContent();
                return true;
            case CLIENT_COMMAND_RESET_PLAYLIST:
                printf("RESET PLAYLIST\n");
                g_Settings()->Set("settings.content.current_playlist_uuid", std::string(""));
                g_Player().ResetPlaylist();
                return true;
                //  Force Next Sheep
            case CLIENT_COMMAND_NEXT:
                popOSD(Hud::Next);
                BeginAwaitingContent();

                /*if (g_Player().m_CurrentClips.size() > 1) {
                    auto [fadeInTime, _] =
                    g_Player().m_CurrentClips[0]->GetTransitionLength();
                    auto [__ , fadeOutTime] =
                    g_Player().m_CurrentClips[1]->GetTransitionLength();


                    g_Player().m_CurrentClips[0]->SetTransitionLength(fadeInTime, 1);
                    g_Player().m_CurrentClips[1]->SetTransitionLength(1,fadeOutTime);

                }*/

                g_Player().SkipToNext();
                EDreamClient::SendStateUpdate();
                return true;
                //    Repeat sheep
            case CLIENT_COMMAND_REPEAT:
                {
                    PlaybackMode currentMode = g_Player().GetPlaylistManager().getPlaybackMode();
                    if (currentMode == PlaybackMode::Repeat) {
                        g_Player().GetPlaylistManager().setPlaybackMode(PlaybackMode::Normal);
                        g_Log->Info("Playback mode: Normal");
                    } else {
                        popOSD(Hud::Repeat);
                        g_Player().GetPlaylistManager().setPlaybackMode(PlaybackMode::Repeat);
                        g_Log->Info("Playback mode: Repeat");
                    }
                }
                return true;
            case CLIENT_COMMAND_SHUFFLE:
                {
                    PlaybackMode currentMode = g_Player().GetPlaylistManager().getPlaybackMode();
                    if (currentMode == PlaybackMode::Shuffle) {
                        g_Player().GetPlaylistManager().setPlaybackMode(PlaybackMode::Normal);
                        g_Log->Info("Playback mode: Normal");
                    } else {
                        popOSD(Hud::Shuffle);
                        g_Player().GetPlaylistManager().setPlaybackMode(PlaybackMode::Shuffle);
                        g_Log->Info("Playback mode: Shuffle");
                    }
                }
                return true;
            case CLIENT_COMMAND_PLAYBACK_SLOWER:
                popOSD(Hud::Speed);
                g_Player().MultiplyPerceptualFPS(1.f / 1.1224f);
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_PLAYBACK_FASTER:
                popOSD(Hud::Speed);
                g_Player().MultiplyPerceptualFPS(1.1224f);
                EDreamClient::SendStateUpdate();
                return true;
                //    OSD info.
            case CLIENT_COMMAND_F1:
                m_F1F4Timer.Reset();
                m_HudManager->Toggle("helpmessage");
                g_Log->Info("HUD toggled (F1), syncing state to server");
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_F2:
                m_F1F4Timer.Reset();
                m_HudManager->Toggle("dreamstats");
                g_Log->Info("HUD toggled (F2), syncing state to server");
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SKIP_FW:
                if (!g_Player().IsJumpDisabled()) {
                    popOSD(Hud::Forward10);
                    BeginAwaitingContent();
                }
                g_Player().SkipForward(10);
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_SKIP_BW:
                if (!g_Player().IsJumpDisabled()) {
                    popOSD(Hud::Back10);
                    BeginAwaitingContent();
                }
                g_Player().SkipForward(-10);
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_PAUSE:
                g_Log->Info("Pause command");
                {
                const bool currentlyPaused = g_Player().IsPaused();
                const bool targetPaused = !currentlyPaused;
                if (currentlyPaused) {
                    popOSD(Hud::Play);
                } else {
                    popOSD(Hud::Pause);
                }
                m_bPaused = targetPaused;
                g_Player().SetPaused(targetPaused, true);
                }
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_CREDIT:
                m_HudManager->Toggle("dreamcredits");
                EDreamClient::SendStateUpdate();
                return true;
            case CLIENT_COMMAND_WEBPAGE:
                // Never from the screensaver, which may be all that stands in front of a
                // locked session: the V key, or the remote control's "web", would start a
                // browser there (security review C1, N12).
                if (ClientMode() == "screensaver")
                {
                    g_Log->Warning("Not opening the dream's web page: running as the screensaver");
                    return true;
                }
                if (data && !data->dreamData.frontendUrl.empty())
                {
                    const std::string& url = data->dreamData.frontendUrl;
                    if (IsSafeWebUrl(url))
                        PlatformUtils::OpenURLExternally(url);
                    else
                        g_Log->Warning("Not opening dream %s's web page: its URL isn't a plain https link (%zu bytes)",
                                       data->dreamData.uuid.c_str(), url.size());
                }
                return true;
            case CLIENT_COMMAND_BRIGHTNESS_UP:
                if (g_Player().Renderer()->GetBrightness() < 1) {
                    m_Brightness++;
                    g_Player().Renderer()->SetBrightness(TapsToBrightness(m_Brightness));
                }
                popOSD(Hud::Brightness);
                return true;
            case CLIENT_COMMAND_BRIGHTNESS_DOWN:
                if (g_Player().Renderer()->GetBrightness() > -1) {
                    m_Brightness--;
                    g_Player().Renderer()->SetBrightness(TapsToBrightness(m_Brightness));
                }
                popOSD(Hud::Brightness);
                return true;
        }
        return false;
    }

    virtual bool HandleOneEvent(DisplayOutput::spCEvent& _event)
    {
        if (_event->Type() == DisplayOutput::CEvent::Event_KEY)
        {
#if defined(WIN32)
            // While an ImGui overlay (Settings / first-run wizard) is active, it owns keyboard focus.
            // Swallow player hotkeys so typing into text fields doesn't trigger playback actions.
            if (SettingsDialogWin32_HasPendingOrVisible() || FirstTimeSetupWin32_IsWizardVisible())
                return true;
#endif
            DisplayOutput::spCKeyEvent spKey =
                std::dynamic_pointer_cast<DisplayOutput::CKeyEvent>(_event);
            if (!spKey->m_bPressed) return true;  // ignore key-release events
            switch (spKey->m_Code)
            {
                    // Vote for sheep.
                case DisplayOutput::CKeyEvent::KEY_UP:
                    return ExecuteCommand(CLIENT_COMMAND_LIKE);
                case DisplayOutput::CKeyEvent::KEY_DOWN:
                    return ExecuteCommand(CLIENT_COMMAND_DISLIKE);
                    // Report
                case DisplayOutput::CKeyEvent::KEY_B:
                    return ExecuteCommand(CLIENT_COMMAND_REPORT);

                    // Repeat current sheep
                case DisplayOutput::CKeyEvent::KEY_LEFT:
                    return ExecuteCommand(CLIENT_COMMAND_PREVIOUS);
                    // Force Next Sheep
                case DisplayOutput::CKeyEvent::KEY_RIGHT:
                    return ExecuteCommand(CLIENT_COMMAND_NEXT);
                    // Repeat sheep
                case DisplayOutput::CKeyEvent::KEY_R:
                    return ExecuteCommand(CLIENT_COMMAND_REPEAT);
                case DisplayOutput::CKeyEvent::KEY_H:
                    return ExecuteCommand(CLIENT_COMMAND_SHUFFLE);
                case DisplayOutput::CKeyEvent::KEY_A:
                    return ExecuteCommand(CLIENT_COMMAND_PLAYBACK_SLOWER);
                case DisplayOutput::CKeyEvent::KEY_D:
                    return ExecuteCommand(CLIENT_COMMAND_PLAYBACK_FASTER);
                    // Set Speed
                case DisplayOutput::CKeyEvent::KEY_0:
                    return ExecuteCommand(CLIENT_COMMAND_PAUSE);
                case DisplayOutput::CKeyEvent::KEY_1:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_1);
                case DisplayOutput::CKeyEvent::KEY_2:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_2);
                case DisplayOutput::CKeyEvent::KEY_3:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_3);
                case DisplayOutput::CKeyEvent::KEY_4:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_4);
                case DisplayOutput::CKeyEvent::KEY_5:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_5);
                case DisplayOutput::CKeyEvent::KEY_6:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_6);
                case DisplayOutput::CKeyEvent::KEY_7:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_7);
                case DisplayOutput::CKeyEvent::KEY_8:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_8);
                case DisplayOutput::CKeyEvent::KEY_9:
                    return ExecuteCommand(CLIENT_COMMAND_SPEED_9);
                    // Help and stats info.
                case DisplayOutput::CKeyEvent::KEY_F1:
                    return ExecuteCommand(CLIENT_COMMAND_F1);
                case DisplayOutput::CKeyEvent::KEY_F2:
                    return ExecuteCommand(CLIENT_COMMAND_F2);

                    // Reset playlist
                case DisplayOutput::CKeyEvent::KEY_N:
                    return ExecuteCommand(CLIENT_COMMAND_RESET_PLAYLIST);
                    // prev/next
                case DisplayOutput::CKeyEvent::KEY_J:
                    return ExecuteCommand(CLIENT_COMMAND_SKIP_BW);
                case DisplayOutput::CKeyEvent::KEY_L:
                    return ExecuteCommand(CLIENT_COMMAND_SKIP_FW);
                case DisplayOutput::CKeyEvent::KEY_K:
                    return ExecuteCommand(CLIENT_COMMAND_PAUSE);
                case DisplayOutput::CKeyEvent::KEY_C:
                    return ExecuteCommand(CLIENT_COMMAND_CREDIT);
                case DisplayOutput::CKeyEvent::KEY_V:
                    return ExecuteCommand(CLIENT_COMMAND_WEBPAGE);
                case DisplayOutput::CKeyEvent::KEY_W:
                    return ExecuteCommand(CLIENT_COMMAND_BRIGHTNESS_UP);
                case DisplayOutput::CKeyEvent::KEY_S:
                    return ExecuteCommand(CLIENT_COMMAND_BRIGHTNESS_DOWN);
                case DisplayOutput::CKeyEvent::KEY_F:
                    g_Player().Display()->ToggleFullscreen();
                    RestartCursorIdleTimer();
                    return true;
                //    All other keys needs to be ignored, they are handled somewhere
                // else...
                default:
                    return false;
            }
        }
        return false;
    }

    virtual bool HandleEvents()
    {
        RenderThread::Mark();  // Commands run here too, on the render thread.
        DisplayOutput::spCDisplayOutput spDisplay = g_Player().Display();
        if (!spDisplay)
            return true;

        // Handle events.
        DisplayOutput::spCEvent spEvent;
        while (spDisplay->GetEvent(spEvent))
        {
            if (HandleOneEvent(spEvent) == false)
                return false;
        }

        // Process any commands enqueued from background threads (remote control).
        ProcessCommandQueue();

        return true;
    }

    std::string GetVersion() { return PlatformUtils::GetAppVersion(); }


};

#endif // CLIENT_H_INCLUDED
