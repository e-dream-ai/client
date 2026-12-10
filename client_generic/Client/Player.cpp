#include <shared_mutex>
#include <boost/thread.hpp>
#include <boost/thread/thread.hpp>
#include <boost/thread/xtime.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>

#ifdef WIN32
#include <windows.h>
#endif

#if defined(WIN32) && !defined(_MSC_VER)
#include <dirent.h>
#endif
#include <math.h>
#include <limits>
#include <string>
#include <algorithm>
#include <cstdlib>
#include "StringFormat.h"
#include <thread>
#include <condition_variable>
#include <mutex>
#include <unordered_set>

#include "Log.h"
#include "StepTimer.h"
#include "MathBase.h"
#include "Player.h"
#include "client.h"
#include "base.h"
#include "clientversion.h"


#ifdef WIN32
//#include "DisplayD3D12.h"
//#include "RendererD3D12.h"
#include "../DisplayOutput/D3D11/DisplayDX11.h"
#include "../DisplayOutput/D3D11/RendererDX11.h"
#elif defined(MAC)
#include "DisplayMetal.h"
#include "RendererMetal.h"
#else  // Linux
#include "DisplayVulkan.h"
#include "RendererVulkan.h"
#endif

#include "CacheManager.h"
#include "ContentDownloader.h"
#include "DreamPlaylist.h"
#include "PlayCounter.h"
#include "Settings.h"
#include "storage.h"
#include "PlatformUtils.h"
#include "EDreamClient.h"

namespace {
// Natural crossfade length when the playlist does not set transitionTime.
constexpr float kDefaultFadeSeconds = 5.0f;
// transitionTime 0 is a hard cut. Keep a frame or so of fade so the
// crossfade math never divides by zero and the outgoing clip still
// signals its fade-out, which is what starts the transition.
constexpr float kMinFadeSeconds = 0.05f;
}

/*
#include "boost/filesystem/convenience.hpp"
#include "boost/filesystem/operations.hpp"
#include "boost/filesystem/path.hpp" */

#include <boost/filesystem.hpp>

#include "boost/filesystem.hpp"

#ifdef DEBUG
#define PRINTQUEUE(x, y, z, w) PrintQueue(x, y, z, w)
#else
#define PRINTQUEUE(x, y, z, w)
#endif

class CElectricSheep* gClientInstance = nullptr;

static void
PrintQueue(std::string_view _str,
           const Base::CBlockingQueue<std::string>& _history,
           const Base::CBlockingQueue<std::string>& _next,
           const std::vector<ContentDecoder::spCClip>& _currentClips);


using boost::filesystem::directory_iterator;
using boost::filesystem::exists;
//using boost::filesystem::extension;
using boost::filesystem::path;

using namespace DisplayOutput;

using CClip = ContentDecoder::CClip;
using spCClip = ContentDecoder::spCClip;
typedef std::shared_lock<std::shared_mutex> reader_lock;
typedef std::unique_lock<std::shared_mutex> writer_lock;

namespace
{
constexpr double kMinPerceptualFPS = 0.078125;
constexpr double kMaxPerceptualFPS = 320.0;

double ClampPerceptualFPS(double fps)
{
    return std::clamp(fps, kMinPerceptualFPS, kMaxPerceptualFPS);
}
} // namespace

// Clip destructions still running on their detached threads. Shutdown waits
// for them: otherwise the main thread can go on into exit() and destroy the
// log (and other statics) while one of them still logs (#873).
static std::mutex s_clipDestroysMutex;
static std::condition_variable s_clipDestroysDone;
static int s_clipDestroysRunning = 0;

// Waits up to _timeout for every destroyClipAsync thread to finish. Returns
// false if some were still running.
static bool waitForClipDestroys(std::chrono::milliseconds _timeout)
{
    std::unique_lock lock(s_clipDestroysMutex);
    return s_clipDestroysDone.wait_for(lock, _timeout,
                                       [] { return s_clipDestroysRunning == 0; });
}

// Async destruction of a clip. The destructor may be delayed by a
// catch up streaming mechanism for caching
void destroyClipAsync(ContentDecoder::spCClip clip) {
    if (!clip)
        return;

    // Render resources must never be destroyed by the detached decoder cleanup
    // thread: Vulkan command pools and resource lifetimes require external
    // synchronization with rendering.
    clip->ReleaseRenderResources();
    {
        std::scoped_lock lock(s_clipDestroysMutex);
        ++s_clipDestroysRunning;
    }
    std::thread([clip = std::move(clip)]() mutable {
        // Decoder shutdown can block while its worker exits, but all render-owned
        // resources have already been released safely on the player thread.
        clip = nullptr;
        std::scoped_lock lock(s_clipDestroysMutex);
        if (--s_clipDestroysRunning == 0)
            s_clipDestroysDone.notify_all();
    }).detach();
}

// MARK: - Setup & lifecycle
CPlayer::CPlayer() : m_isFirstPlay(true), m_offlineMode(false), m_pendingSeekCrossfade(false)
{
    m_DecoderFps = 23; //	http://en.wikipedia.org/wiki/23_(numerology)
    m_PerceptualFPS = 20;
    m_DisplayFps = 60;
    m_bFullscreen = true;
    m_InitPlayCounts = true;
    m_MultiDisplayMode = kMDSharedMode;
    m_bStarted = false;
    m_CapClock = 0.0;
    m_TimelineTime = 0.0;
    m_transitionDuration = kDefaultFadeSeconds;
#ifdef WIN32
    m_hWnd = nullptr;
    m_previewParentHwnd = nullptr;
    m_isScreenSaverRun = false;
#endif
    
    m_playlistManager = std::make_unique<PlaylistManager>();
}

void CPlayer::EnqueuePlayDream(std::string uuid, int64_t frameNumber)
{
    std::scoped_lock lock(m_pendingCommandMutex);
    m_pendingCommands.push_back(
        {PendingCommandType::PlayDream, std::move(uuid), frameNumber, nullptr,
         {}, false, {}, false});
}

void CPlayer::EnqueuePlaylistChange(std::string uuid,
                                    std::shared_ptr<const PreparedPlaylist> prepared,
                                    std::string endReason)
{
    PendingCommand command{PendingCommandType::ChangePlaylist, std::move(uuid), -1, nullptr,
                           {}, false, {}, false, std::move(endReason)};
    command.preparedPlaylist = std::move(prepared);
    std::scoped_lock lock(m_pendingCommandMutex);
    m_pendingCommands.push_back(std::move(command));
    m_playlistQueued = true;
}

void CPlayer::EnqueuePlaylistInitialization(std::string playlistUuid,
                                            std::string resumeDreamUuid,
                                            bool offline)
{
    // For the mode the command will set: after an offline start the player is still
    // offline while it prepares the server playlist for signing in.
    auto prepared = m_playlistManager->preparePlaylist(playlistUuid, offline);
    PendingCommand command{PendingCommandType::InitializePlaylist, std::move(playlistUuid), -1,
                           nullptr, {}, false, std::move(resumeDreamUuid), offline};
    command.preparedPlaylist = std::move(prepared);
    std::scoped_lock lock(m_pendingCommandMutex);
    m_pendingCommands.push_back(std::move(command));
    m_playlistQueued = true;
}

void CPlayer::EnqueuePreparedDream(std::shared_ptr<const Cache::Dream> dream,
                                   std::string streamingPath, int64_t frameNumber,
                                   std::string endReason)
{
    if (!dream || m_shutdownFlag.load())
        return;

    std::scoped_lock lock(m_pendingCommandMutex);
    m_pendingCommands.push_back(
        {PendingCommandType::PlayPreparedDream, dream->uuid, frameNumber,
         std::move(dream), std::move(streamingPath), false, {}, false,
         std::move(endReason)});
}

void CPlayer::EnqueuePreparedPreload(std::shared_ptr<const Cache::Dream> dream,
                                     std::string streamingPath, bool seamless)
{
    if (!dream || m_shutdownFlag.load())
        return;

    std::scoped_lock lock(m_pendingCommandMutex);
    m_pendingCommands.push_back(
        {PendingCommandType::PreloadPreparedDream, dream->uuid, -1,
         std::move(dream), std::move(streamingPath), seamless, {}, false});
}

void CPlayer::ReapBackgroundTasks()
{
    std::scoped_lock lock(m_backgroundTaskMutex);
    auto it = m_backgroundTasks.begin();
    while (it != m_backgroundTasks.end())
    {
        if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            try
            {
                it->get();
            }
            catch (const std::exception& e)
            {
                g_Log->Error("Background player task failed: %s", e.what());
            }
            it = m_backgroundTasks.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void CPlayer::WaitForBackgroundTasks()
{
    std::vector<std::future<void>> tasks;
    {
        std::scoped_lock lock(m_backgroundTaskMutex);
        tasks.swap(m_backgroundTasks);
    }

    for (auto& task : tasks)
    {
        if (!task.valid())
            continue;
        try
        {
            task.get();
        }
        catch (const std::exception& e)
        {
            g_Log->Error("Background player task failed during shutdown: %s", e.what());
        }
    }
}

void CPlayer::ProcessPendingCommands()
{
    ReapBackgroundTasks();

    std::deque<PendingCommand> commands;
    {
        std::scoped_lock lock(m_pendingCommandMutex);
        commands.swap(m_pendingCommands);
    }

    if (commands.empty())
        return;

    if (m_updateThreadId == std::thread::id{})
        m_updateThreadId = std::this_thread::get_id();

    for (auto& command : commands)
    {
        switch (command.type)
        {
        case PendingCommandType::ChangePlaylist:
        {
            writer_lock lock(m_UpdateMutex);
            g_Log->Info("Applying queued playlist change on the player thread: %s",
                        command.uuid.c_str());
            if (SetPlaylist(command.uuid, false, std::move(command.preparedPlaylist)))
            {
                MarkPlayEnd(command.endReason);
                SetTransitionDuration(1.0f);
                StartTransition();
            }
            break;
        }
        case PendingCommandType::PlayDream:
            g_Log->Info("Applying queued dream change on the player thread: %s",
                        command.uuid.c_str());
            PlayDreamNow(command.uuid, command.frameNumber);
            break;
        case PendingCommandType::PlayPreparedDream:
            g_Log->Info("Applying prepared dream on the player thread: %s",
                        command.uuid.c_str());
            if (command.dream && !command.streamingPath.empty())
                command.dream->setStreamingUrl(command.streamingPath);
            ApplyPreparedDream(command.dream, command.frameNumber,
                               command.endReason);
            break;
        case PendingCommandType::PreloadPreparedDream:
            ApplyPreparedPreload(command.dream, command.streamingPath,
                                 command.seamless);
            break;
        case PendingCommandType::InitializePlaylist:
        {
            writer_lock lock(m_UpdateMutex);
            g_Log->Info("Initializing %s playlist on the player thread: %s",
                        command.offline ? "offline" : "online",
                        command.uuid.c_str());
            SetOfflineMode(command.offline);
            if (m_currentClip)
            {
                MarkPlayEnd("playlist_init");
                destroyClipAsync(std::move(m_currentClip));
                m_currentClip = nullptr;
            }
            if (m_nextClip)
            {
                destroyClipAsync(std::move(m_nextClip));
                m_nextClip = nullptr;
            }
            // The next clip is gone, so no preload is in progress. Left set, the flag
            // made IsPreloading() true for good: the dream froze on its last frame
            // and the player paused and unpaused every frame (#1047).
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID.clear();

            bool initialized = command.resumeDreamUuid.empty()
                ? SetPlaylist(command.uuid, false, std::move(command.preparedPlaylist))
                : SetPlaylistAtDream(command.uuid, command.resumeDreamUuid, false,
                                     std::move(command.preparedPlaylist));
            if (initialized)
                m_hasStarted = true;
            break;
        }
        }
    }
}

void CPlayer::SetOfflineMode(bool offline)
{
    m_offlineMode.store(offline);
    if (m_playlistManager)
    {
        m_playlistManager->setOfflineMode(offline);
    }
    g_Log->Info("Player offline mode set to: %s", offline ? "true" : "false");
}

bool CPlayer::IsOfflineMode() const
{
    return m_offlineMode.load();
}

/*
        SetHWND().

*/
#ifdef WIN32
void CPlayer::SetHWND(HWND _hWnd)
{
    g_Log->Info("Got hwnd... (%p)", static_cast<void*>(_hWnd));
    // In preview mode (/p), Windows provides a parent window to embed into.
    // In non-preview mode, we create our own top-level windows and only set
    // the message window once (keep the first created one).
    if (g_Client() && g_Client()->IsPreview())
    {
        m_previewParentHwnd = _hWnd;
        return;
    }

    if (m_hWnd == nullptr)
    {
        m_hWnd = _hWnd;
        PlatformUtils::Win32SetMessageWindow(static_cast<void*>(_hWnd));
    }
}
#endif


int CPlayer::AddDisplay([[maybe_unused]] uint32_t screen,
                        CGraphicsContext _graphicsContext,
                        [[maybe_unused]] bool _blank)
{
    DisplayOutput::spCDisplayOutput spDisplay;
    DisplayOutput::spCRenderer spRenderer;

    static bool detectgold = true;
    if (detectgold)
    {
        detectgold = false;
        std::string content = g_Settings()->Root() + "content";
        std::string watchFolder =
            g_Settings()->Get("settings.content.sheepdir", content) + PATH_SEPARATOR + "mp4" + PATH_SEPARATOR;
    }
    // Logical size at 96 DPI reference; CreateDisplayWindow maps to monitor DPI then clamps to
    // the work area. Default is 720p-class (was 1080p) so windowed startups are smaller.
    uint32_t w = 1280;
    uint32_t h = 720;

#ifdef WIN32
    g_Log->Info("Attempting to open %s...", CDisplayDX11::Description());

    spDisplay = std::make_shared<DisplayOutput::CDisplayDX11>();
    // spDisplay->SetScreen(screen); 

    if (auto* dx11 = dynamic_cast<DisplayOutput::CDisplayDX11*>(spDisplay.get()))
    {
        dx11->SetTargetMonitorIndex(screen);
        // Fullscreen is always a borderless window, never DXGI exclusive fullscreen:
        // exclusive mode on a secondary monitor broke Win32 focus recovery (issue #617),
        // and the flip-model swap chain doesn't support it (issue #749).
    }


    if (spDisplay == nullptr)
    {
        g_Log->Error("Unable to open display");
        return -1;
    }

    HWND displayHwnd = nullptr;
    const bool isPreview = (g_Client() && g_Client()->IsPreview());
    if (isPreview && m_previewParentHwnd)
    {
        displayHwnd = spDisplay->Initialize(m_previewParentHwnd, true);
    }
    else
    {
        // Always create a new top-level window outside preview mode.
        displayHwnd = spDisplay->Initialize(w, h, m_bFullscreen);
    }

    if (!displayHwnd)
        return -1;

    SetHWND(displayHwnd);

    spRenderer = std::make_shared<CRendererDX11>();
#elif defined(MAC)

    g_Log->Info("Attempting to open %s...", CDisplayMetal::Description());
    spDisplay = std::make_shared<CDisplayMetal>();

    if (spDisplay == nullptr)
        return -1;

    if (_graphicsContext != nullptr)
    {
        if (!spDisplay->Initialize(_graphicsContext, true))
            return -1;

        spDisplay->ForceWidthAndHeight(w, h);
    }

    spRenderer = std::make_shared<CRendererMetal>();

#else  // Linux — Vulkan

    g_Log->Info("Attempting to open Vulkan display...");
    spDisplay = std::make_shared<CDisplayVulkan>();

    if (spDisplay == nullptr)
        return -1;

    if (!spDisplay->Initialize(w, h, m_bFullscreen))
        return -1;

    spRenderer = std::make_shared<CRendererVulkan>();

#endif  // !WIN32

    //	Start renderer & set window title.
    if (spRenderer->Initialize(spDisplay) == false)
        return -1;
    spDisplay->Title("infinidream");

    {
        auto du = std::make_shared<DisplayUnit>();

        du->spRenderer = spRenderer;
        du->spDisplay = spDisplay;

        std::scoped_lock lockthis(m_displayListMutex);

        if (g_Settings()->Get("settings.player.reversedisplays", false) == true)
            m_displayUnits.insert(m_displayUnits.begin(), du);
        else
            m_displayUnits.push_back(du);
    }

    return (int)m_displayUnits.size() - 1;
}

/*
 */
bool CPlayer::Startup()
{
    // m_DisplayFps is detected from the display every frame (issue #749); the old
    // settings.player.display_fps setting is no longer read.
    //	Grab some paths for the decoder.
    std::string content = g_Settings()->Root() + "content/";

#ifndef LINUX_GNU
    // Common for mac & win
    std::string scriptRoot =
        g_Settings()->Get("settings.app.InstallDir", PlatformUtils::GetWorkingDir()) +
        "Scripts";
#else
    std::string scriptRoot =
        g_Settings()->Get("settings.app.InstallDir", std::string(SHAREDIR)) +
        "Scripts";
#endif
    std::string watchFolder = g_Settings()->Get("settings.content.sheepdir", content) +
         "/mp4/";

    if (TupleStorage::IStorageInterface::CreateFullDirectory(content.c_str()))
    {
        // TODO is this still used ?
        //if (m_InitPlayCounts)
        //    g_PlayCounter().SetDirectory(content);
    }

    //  Tidy up the paths.
    path scriptPath = scriptRoot;
    path watchPath = watchFolder;

    m_NextClipInfoQueue.setMaxQueueElements(10);

    //	Create decoder last.
    g_Log->Info("Starting decoder...");

    m_bStarted = false;

    return true;
}

void CPlayer::ForceWidthAndHeight(uint32_t du, uint32_t _w, uint32_t _h)
{
    std::scoped_lock lockthis(m_displayListMutex);

    if (du >= m_displayUnits.size())
        return;

    const std::shared_ptr<DisplayUnit> duptr = m_displayUnits[du];

    if (duptr == nullptr)
        return;

#ifdef MAC
    if (duptr->spDisplay)
    {
        spCDisplayOutput disp = duptr->spDisplay;
        disp->ForceWidthAndHeight(_w, _h);
    }
#endif

    for (auto clip : duptr->spClips)
    {
        clip->SetDisplaySize((uint16_t)_w, (uint16_t)_h);
    }
}

void CPlayer::SetVideoRotation(uint32_t du, uint32_t _degrees)
{
    std::scoped_lock lockthis(m_displayListMutex);

    if (du >= m_displayUnits.size())
        return;

    const std::shared_ptr<DisplayUnit> duptr = m_displayUnits[du];

    if (duptr == nullptr || duptr->spRenderer == nullptr)
        return;

    duptr->spRenderer->SetVideoRotation((int)_degrees);
}

/*

*/
void CPlayer::BootstrapLoggedInPlaylist()
{
    auto shouldAbort = [this]() {
        return m_shutdownFlag.load() || g_NetworkManager->IsAborted();
    };

    if (shouldAbort())
        return;
    // The account this loads: one signed out meanwhile mustn't have its playlist queued
    // over the cache's, or over the next account's (#1076).
    const uint64_t generation = EDreamClient::AccountGeneration();

    if (!EDreamClient::fIsWebSocketConnected.load()) {
        g_Log->Info("Player bootstrap logged-in: connecting websocket");
        boost::thread webSocketThread(&EDreamClient::ConnectRemoteControlSocket);
    }

    if (shouldAbort())
        return;

    std::string lastPlayedUUID =
        g_Settings()->Get("settings.content.last_played_uuid", std::string{});
    auto clientPlaylistId =
        g_Settings()->Get("settings.content.current_playlist_uuid", std::string(""));

    auto serverPlaylistId = EDreamClient::GetCurrentServerPlaylist();

    if (shouldAbort())
        return;
    // Hello found the session dead and signed out, which queued the cache's playlist; or
    // the account signed out while Hello waited, maybe with another signed in since.
    if (!EDreamClient::IsLoggedIn() || EDreamClient::AccountGeneration() != generation)
    {
        g_Log->Info("Player bootstrap logged-in: signed out meanwhile, not loading the playlist");
        return;
    }
    if (serverPlaylistId != clientPlaylistId) {
        g_Settings()->Set("settings.content.current_playlist_uuid", serverPlaylistId);
        lastPlayedUUID = "";
    }

    if (shouldAbort())
        return;
    EnqueuePlaylistInitialization(serverPlaylistId, lastPlayedUUID, false);
}

void CPlayer::EnsureOnlinePlaybackAfterSignIn()
{
    std::scoped_lock taskLock(m_backgroundTaskMutex);
    m_backgroundTasks.emplace_back(std::async(std::launch::async, [this]() {
        if (m_shutdownFlag.load() || g_NetworkManager->IsAborted())
            return;
        if (!EDreamClient::IsLoggedIn())
            return;
        g_Log->Info("Sign-in: loading the account's playlist and quota");
        BootstrapLoggedInPlaylist();
    }));
}

void CPlayer::LoadAccountAfterSignIn()
{
    if (!m_bStarted)
    {
        // Stopped, as after a sign-out: the next Start() or ResumeAfterPause() runs startup,
        // which sees the sign-in and loads the account. A playlist queued while signed out
        // mustn't stop the resume from running it.
        g_Log->Info("Sign-in: player stopped, startup will load the account when it resumes");
        m_playlistQueued = false;
        return;
    }
    if (!m_playlistQueued.load())
    {
        g_Log->Info("Sign-in: startup hasn't queued a playlist yet and will load the account");
        return;
    }
    EnsureOnlinePlaybackAfterSignIn();
}

void CPlayer::PlayCacheAfterSignOut(bool resume)
{
    // Sign-out stopped the player to save the resume point. If it was playing, it goes on
    // playing, from the cache: running again, or the next sign-in would wait for a resume
    // that never comes, and background work would see the shutdown flag and quit.
    // Paused (the Mac preferences sheet), it stays paused until ResumeAfterPause().
    if (resume)
    {
        m_shutdownFlag = false;
        m_bStarted.exchange(true);
    }
    SetOfflineMode(true);
    // An empty uuid: the cached playlist fallback, built with the NSFW setting cleared.
    EnqueuePlaylistInitialization("", "", true);
}

void CPlayer::ReloadPlaylistInBackground(std::string reason)
{
    std::scoped_lock taskLock(m_backgroundTaskMutex);
    m_backgroundTasks.emplace_back(std::async(std::launch::async, [this, reason]() {
        if (m_shutdownFlag.load() || g_NetworkManager->IsAborted() || !m_playlistManager)
            return;
        g_Log->Info("Reloading the playlist: %s", reason.c_str());
        // Before refiltering, which moves the playlist's current dream to one it keeps.
        const std::string playing = m_playlistManager->getCurrentDreamUUID();
        if (!m_playlistManager->refilterPlaylist())
        {
            g_Log->Warning("Reloading the playlist (%s) failed; it changes at the next playlist",
                           reason.c_str());
            return;
        }
        // The dream playing may be one the account can no longer see (NSFW turned off, or
        // signed out): the refiltered playlist keeps it to the end, so move on now.
        if (m_playlistManager->isDreamHidden(playing))
        {
            g_Log->Info("Reloading the playlist (%s): the current dream is hidden now; next",
                        reason.c_str());
            g_Client()->EnqueueCommand(CElectricSheep::eClientCommand::CLIENT_COMMAND_NEXT);
        }
    }));
}

void CPlayer::Start()
{
    if (!m_bStarted)
    {
        // Load evicted UUIDs
        Cache::CacheManager::getInstance().loadEvictedUUIDsFromJson();

        m_CapClock = 0.0;

        m_bStarted.exchange(true);

        // Prepare to start the first video here
        
        // Grab perceptual FPS
        m_PerceptualFPS = g_Settings()->Get("settings.player.perceptual_fps",
                                            m_PerceptualFPS.load());

        // Make sure this is reset before we start the thread
        // This matters on changing accounts and disconnected starts
        m_shutdownFlag = false;
        
        m_playlistQueued = false;
        LaunchStartupThread();
    }
}

// Runs the startup sequence off the render thread: waits for the initial auth,
// then queues the server playlist (signed in) or the cached one (offline).
void CPlayer::LaunchStartupThread()
{
    if (m_startupThread && m_startupThread->joinable())
        m_startupThread->join();

    // We do this async, so client rendering loop doesn't lock
    m_startupThread = std::make_shared<std::thread>([this]{
        // Helper to check if we should abort startup
        auto shouldAbort = [this]() {
            return m_shutdownFlag.load() || g_NetworkManager->IsAborted();
        };

        if (shouldAbort()) return;

        // Wait for initial auth to complete before deciding online vs offline path.
        // This runs on the player startup thread, so it doesn't block the main/render thread.
        while (!EDreamClient::HasCompletedInitialAuth() && !shouldAbort()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (shouldAbort()) return;

        std::string lastPlayedUUID = g_Settings()->Get(
            "settings.content.last_played_uuid", std::string{});

        auto clientPlaylistId = g_Settings()->Get("settings.content.current_playlist_uuid", std::string(""));

        if (EDreamClient::IsLoggedIn()) {
            if (shouldAbort()) return;
            BootstrapLoggedInPlaylist();
        } else {
            if (shouldAbort()) return;

            // Not logged in (including transient auth/server outage): play from cache only.
            // This avoids blocking startup on server calls for streaming links/metadata.
            if (EDreamClient::IsLoggedIn()) {
                // Signed in while this thread was preparing the offline playlist.
                BootstrapLoggedInPlaylist();
            } else {
                EnqueuePlaylistInitialization(clientPlaylistId, lastPlayedUUID, true);
            }
        }
    });
}

void CPlayer::ResumeAfterPause()
{
    m_shutdownFlag = false;
    m_bStarted.exchange(true);

    // Stop() during startup (Preferences opened right after launch) aborts the
    // startup thread before it queues a playlist, which would leave the player
    // with nothing to play until relaunch. Run startup again (client#893).
    if (!m_playlistQueued.load())
    {
        g_Log->Info("Resume: startup was interrupted before a playlist was queued, restarting it");
        LaunchStartupThread();
    }
}

void CPlayer::Stop()
{
    m_shutdownFlag = true;
    SetFirstRunWizardPlaybackHold(false);

    if (m_startupThread && m_startupThread->joinable()) {
        m_startupThread->join();
    }
    
    writer_lock l(m_UpdateMutex);
    // Settings thumbnail / preview must not overwrite resume position — otherwise
    // the next real screensaver (hot corner) continues mid-clip from the preview.
    if (m_bStarted && m_currentClip &&
        !(g_Client() && g_Client()->IsPreview()))
    {
        // Don't save the path if it's a link
        auto uuid = m_currentClip->GetClipMetadata().dreamData.uuid;
        g_Settings()->Set("settings.content.last_played_uuid", uuid);

        g_Settings()->Set("settings.content.last_played_frame",
                          (uint64_t)m_currentClip->GetCurrentFrameIdx());

        g_Settings()->Set("settings.content.last_played_fps", m_DecoderFps.load());

        g_Settings()->Set("settings.player.perceptual_fps", m_PerceptualFPS.load());
    }

    m_bStarted = false;

    ReportPlaybackEnd("stop");
    
    // Save evicted UUIDs
    Cache::CacheManager::getInstance().saveEvictedUUIDsToJson();
}

/*
 */
// Closes the clips, and with them their video files, so the content folder can move
// (#603): Windows can't rename or delete a file that's open. Returns the dream and frame
// that were playing, for EnqueuePlayDream if the move doesn't happen. Not from the render
// thread: it takes m_UpdateMutex and waits for the decoders to close.
std::pair<std::string, int64_t> CPlayer::ReleaseClips()
{
    std::pair<std::string, int64_t> playing{"", -1};
    {
        writer_lock lock(m_UpdateMutex);
        for (auto* clip : {&m_currentClip, &m_nextClip})
        {
            if (!*clip)
                continue;
            if (clip == &m_currentClip)
            {
                playing = {(*clip)->GetClipMetadata().dreamData.uuid,
                           static_cast<int64_t>((*clip)->GetCurrentFrameIdx())};
                MarkPlayEnd("content_move");
            }
            if ((*clip)->GetClipMetadata().path.substr(0, 4) == "http")
                (*clip)->GetDecoder()->signalShutdown();
            destroyClipAsync(std::move(*clip));
            *clip = nullptr;
        }
        m_nextDreamDecision = std::nullopt;
        m_isTransitioning = false;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID.clear();
    }
    if (!waitForClipDestroys(std::chrono::seconds(5)))
        g_Log->Warning("Clips still closing after 5 s; the content move may find files open");
    g_Log->Info("Released the clips (was playing %s)", playing.first.c_str());
    return playing;
}

bool CPlayer::Shutdown(void)
{
    g_Log->Info("CPlayer::Shutdown()\n");

    Stop();

    m_shutdownFlag = true;
    WaitForBackgroundTasks();

    // Release clip-owned Vulkan resources before dropping the displays and
    // renderer. Decoder teardown may continue asynchronously after its render
    // references have been removed.
    {
        writer_lock lock(m_UpdateMutex);
        if (m_currentClip)
        {
            if (m_currentClip->GetClipMetadata().path.substr(0, 4) == "http")
                m_currentClip->GetDecoder()->signalShutdown();
            destroyClipAsync(std::move(m_currentClip));
            m_currentClip = nullptr;
        }
        if (m_nextClip)
        {
            if (m_nextClip->GetClipMetadata().path.substr(0, 4) == "http")
                m_nextClip->GetDecoder()->signalShutdown();
            destroyClipAsync(std::move(m_nextClip));
            m_nextClip = nullptr;
        }
        m_nextDreamDecision = std::nullopt;
        m_isTransitioning = false;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID.clear();
    }

    // Outside m_UpdateMutex. In the app, the shutdown watchdog's _exit() may end
    // the wait early, which is fine: _exit() runs no destructors.
    if (!waitForClipDestroys(std::chrono::seconds(3)))
        g_Log->Warning("Clip destruction still running after 3 s at shutdown");
    // The decoders those clips left open for reuse hold the renderer's device.
    ContentDecoder::CContentDecoder::ReleaseIdleCodecContexts();

#ifdef LINUX_GNU
    // Decoders still tearing down hold their own references to the device.
    ContentDecoder::CContentDecoder::ReleaseSharedVulkanDevice();
#endif

    {
        std::scoped_lock lock(m_pendingCommandMutex);
        m_pendingCommands.clear();
    }

    {
        std::scoped_lock lock(m_displayListMutex);
        m_displayUnits.clear();
        m_OverlayDisplayUnit.store(0);
    }

    m_bStarted = false;

    return true;
}

CPlayer::~CPlayer()
{
    m_shutdownFlag = true;
    WaitForBackgroundTasks();
    m_playlistManager = nullptr;
    //	Mark singleton as properly shutdown, to track unwanted access after this
    // point.
    SingletonActive(false);
}

// MARK: - Update and rendering
bool CPlayer::BeginFrameUpdate()
{
    if (m_bPaused || IsFirstRunWizardPlaybackHold())
    {
        // Keep the frame clock running while paused, so the first tick after a
        // resume has a normal delta instead of the whole pause (client#747).
        m_LastFrameRealTime = m_Timer.Time();
        return true;
    }

    MaybeTestStall();

    double newTime = m_Timer.Time();
    if (m_LastFrameRealTime == 0.0)
        m_LastFrameRealTime = newTime;
    double delta = newTime - m_LastFrameRealTime;
    //Avoid huge timesteps when debugging
    constexpr double SLOWEST_FRAMES_PER_SECOND = 10.0;
    if (delta > 1.0 / SLOWEST_FRAMES_PER_SECOND)
    {
        ++m_HeartbeatClampedTicks;
        m_HeartbeatLostMs += (delta - 1.0 / SLOWEST_FRAMES_PER_SECOND) * 1000.0;
    }
    delta = std::fmin(delta, 1.0 / SLOWEST_FRAMES_PER_SECOND);
    m_LastFrameRealTime = newTime;
    m_TimelineTime += delta;

    writer_lock l(m_UpdateMutex);

/*    if (m_currentClip) {
        m_currentClip->Update(m_TimelineTime);
    }

    if (m_nextClip) {
        if (!m_nextClip->HasFinished()) {
            m_nextClip->Update(m_TimelineTime);
        }
    }*/
    
    ReportPlayback();

    return true;
}

// MARK: - Playback reporting

void CPlayer::ReportPlayback()
{
    if (!m_currentClip)
        return;

    const std::string uuid = m_currentClip->GetClipMetadata().dreamData.uuid;
    PlayReport finished;
    {
        std::scoped_lock lock(m_playReportMutex);
        const bool sameClip = m_playReport.clip.lock() == m_currentClip;
        const bool seekContinuation = !sameClip &&
            m_seekClip.lock() == m_currentClip && m_playReport.uuid == uuid &&
            m_playReport.endReason.empty();
        if (sameClip || seekContinuation)
        {
            m_playReport.clip = m_currentClip;
            if (m_playReport.endReason.empty())
            {
                m_playReport.frameIdx = m_currentClip->GetCurrentFrameIdx();
                m_playReport.frameCount = m_currentClip->GetFrameCount();
                m_playReport.endTime = m_TimelineTime;
            }
            return;
        }

        finished = std::move(m_playReport);
        m_playReport = PlayReport{};
        m_playReport.clip = m_currentClip;
        m_playReport.uuid = uuid;
        m_playReport.startTime = m_playReport.endTime = m_TimelineTime;
        m_seekClip.reset();
    }

    if (!finished.uuid.empty())
        SendPlayFinished(finished, "natural");
    // @TODO : Will later need more context eg screen, isScreenSaver, hardware id, etc
    EDreamClient::SendPlayingDream(uuid);
}

void CPlayer::ReportPlaybackEnd(std::string_view reason)
{
    PlayReport finished;
    {
        std::scoped_lock lock(m_playReportMutex);
        if (m_playReport.uuid.empty())
            return;
        finished = std::move(m_playReport);
        m_playReport = PlayReport{};
        m_seekClip.reset();
    }
    SendPlayFinished(finished, reason);
}

void CPlayer::MarkPlayEnd(std::string_view reason)
{
    std::scoped_lock lock(m_playReportMutex);
    if (!m_playReport.uuid.empty() && m_playReport.endReason.empty())
        m_playReport.endReason = reason;
}

void CPlayer::SendPlayFinished(const PlayReport& play,
                               std::string_view defaultReason)
{
    const std::string_view reason =
        play.endReason.empty() ? defaultReason : play.endReason;
    g_Log->Info("Finished dream %s (%s) at frame %u/%u after %.1fs",
                play.uuid.c_str(), std::string(reason).c_str(), play.frameIdx,
                play.frameCount, play.endTime - play.startTime);
    EDreamClient::SendFinishedDream(play.uuid, reason, play.frameIdx,
                                    play.frameCount,
                                    play.endTime - play.startTime);
}

bool CPlayer::EndFrameUpdate()
{
#ifndef USE_METAL
    /* double capFPS = spFD->GetFps(m_PlayerFps, m_DisplayFps);
    if (spFD && capFPS > 0.000001)
        FpsCap(capFPS);*/
#endif

    return true;
}

void CPlayer::SetOverlayDisplayUnit(uint32_t du)
{
    DisplayOutput::spCRenderer from, to;
    {
        std::scoped_lock lockthis(m_displayListMutex);

        const uint32_t old = m_OverlayDisplayUnit.load();
        if (du == old || du >= m_displayUnits.size())
            return;
        if (old < m_displayUnits.size())
            from = m_displayUnits[old]->spRenderer;
        to = m_displayUnits[du]->spRenderer;
        m_OverlayDisplayUnit.store(du);
    }
    // The brightness keys act on the overlay display's renderer.
    if (from)
        to->SetBrightness(from->GetBrightness());
    to->AdoptOverlayText();
}

bool CPlayer::BeginDisplayFrame(uint32_t displayUnit)
{
    std::shared_ptr<DisplayUnit> du;

    {
        std::scoped_lock lockthis(m_displayListMutex);

        if (displayUnit >= m_displayUnits.size())
            return false;

        du = m_displayUnits[displayUnit];
    }

    // External outputs (Syphon/Spout) publish the primary display only.
    du->spRenderer->EnableExternalOutputThisFrame(displayUnit == 0);

    if (du->spRenderer->BeginFrame() == false)
        return false;

    return true;
}

bool CPlayer::EndDisplayFrame(uint32_t displayUnit, bool drawn)
{
    std::shared_ptr<DisplayUnit> du;

    {
        std::scoped_lock lockthis(m_displayListMutex);

        if (displayUnit >= m_displayUnits.size())
            return false;

        du = m_displayUnits[displayUnit];
    }

    return du->spRenderer->EndFrame(drawn);
}

//	Chill the remaining time to keep the framerate.
void CPlayer::FpsCap(const double _cap)
{
    double diff = 1.0 / _cap - (m_Timer.Time() - m_CapClock);
    if (diff > 0.0)
        Base::CTimer::Wait(diff);

    m_CapClock = m_Timer.Time();
}

// MARK: Update function
//bool CPlayer::Update(uint32_t displayUnit, bool& bPlayNoSheepIntro)
bool CPlayer::Update(uint32_t displayUnit)
{
    //g_Log->Info("Player update");
    // todo: need to check this
    std::shared_ptr<DisplayUnit> du;

    {
        std::scoped_lock lockthis(m_displayListMutex);

        if (displayUnit >= m_displayUnits.size())
            return false;

        du = m_displayUnits[displayUnit];
    }

    Base::CStepTimer updateTimer("player Update total");

    if (displayUnit == 0)
    {
        Base::CStepTimer timer("player ProcessPendingCommands");
        ProcessPendingCommands();
        UpdateDisplayFps(du->spDisplay);
    }

    du->spRenderer->Reset(eEverything);
    du->spRenderer->Orthographic();
    du->spRenderer->Apply();

    // In shared multi-display mode we want to render the same content to each
    // monitor window, but we must NOT advance clip/transition state once per
    // display (that causes double-update flicker, odd color/alpha behavior,
    // and unstable transitions).
    size_t displayCount = 1;
    {
        std::scoped_lock lockthis(m_displayListMutex);
        displayCount = m_displayUnits.size();
    }
#ifdef SCREEN_SAVER
    // Screensaver only: Settings thumbnail is often display 0. When it stops,
    // full-screen Preview (display 1+) must still be able to advance playback.
    // Advance at most once per ~frame from whichever display draws first.
    bool sharedRenderOnly = false;
    if ((displayCount > 1) && (m_MultiDisplayMode == kMDSharedMode))
    {
        std::lock_guard<std::mutex> advanceLock(m_SharedAdvanceMutex);
        const double now = m_Timer.Time();
        constexpr double kMinAdvanceInterval = 1.0 / 120.0; // ~half a 60fps frame
        if (m_LastSharedAdvanceTime >= 0.0 &&
            (now - m_LastSharedAdvanceTime) < kMinAdvanceInterval)
        {
            sharedRenderOnly = true;
        }
        else
        {
            m_LastSharedAdvanceTime = now;
        }
    }
#else
    const bool sharedRenderOnly =
        (displayCount > 1) &&
        (m_MultiDisplayMode == kMDSharedMode) &&
        (displayUnit != 0);
#endif

    if (sharedRenderOnly)
    {
        reader_lock l(m_UpdateMutex);
        RenderFrame(du->spRenderer);
        return true;
    }

    writer_lock l(m_UpdateMutex);

    const bool freezePlayback = m_bPaused || IsFirstRunWizardPlaybackHold();

    if (m_currentClip) {
        {
            Base::CStepTimer timer("player current clip Update");
            m_currentClip->Update(m_TimelineTime, freezePlayback);
        }

        // A dream that ended without showing a frame couldn't be opened (no streaming
        // link, no room to stream it, a bad file). It never leaves the buffering state
        // and has no length, so nothing below would ever move on from it: the player
        // sat on the buffering moon for good (#903). Skip to the next dream instead,
        // trying at most once a second in case none of them opens.
        if (m_currentClip->HasFinished() && !m_currentClip->HasStartedPlaying() &&
            !m_isTransitioning && std::chrono::steady_clock::now() >= m_nextUnplayableSkip) {
            m_nextUnplayableSkip = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            const std::string failed = m_currentClip->GetClipMetadata().dreamData.uuid;
            auto decision = m_playlistManager->preflightNextDream(
                Cache::CacheManager::getInstance().canStream(), /*forceNext=*/true);
            if (decision && decision->dream && decision->dream->uuid != failed) {
                g_Log->Warning("Couldn't play %s; moving on to %s", failed.c_str(),
                               decision->dream->uuid.c_str());
                m_unplayableLogged.clear();
                m_nextDreamDecision = std::nullopt;
                if (PlayClip(decision->dream, m_TimelineTime, -1, /*isTransition=*/false)) {
                    m_playlistManager->moveToNextDream(*decision);
                    const float fade = NaturalFadeSeconds(m_currentClip);
                    m_currentClip->SetTransitionLength(fade, fade);
                }
            } else if (m_unplayableLogged != failed) {
                m_unplayableLogged = failed;
                g_Log->Warning("Couldn't play %s, and there's no other dream to play", failed.c_str());
            }
        }
        
        // Only check for transition if we're not buffering anything
        if (!freezePlayback && !IsAnyClipBuffering()) {
            // Check if we need to prepare for transition
            // Skip if we have a pending seek crossfade (user-initiated skip with seek offset)
            if (!m_isTransitioning && !m_nextDreamDecision && !m_pendingSeekCrossfade &&
                std::chrono::steady_clock::now() >= m_nextTransitionPreflight &&
                shouldPrepareTransition(m_currentClip)) {
                // A preload already in progress (a manual transition) comes first: wait
                // for it. This used to pause the player, but the client loop unpaused it
                // in the same frame, since it doesn't count preloading as buffering, so
                // the player paused and unpaused every frame and each change pinged the
                // server, ~240 times a second (#1047). The clip holds its last frame
                // anyway.
                if (IsPreloading()) {
                    WaitForPreload();
                } else {
                    m_preloadWaitStart.reset();
                    // Get the next dream decision
                    g_Log->Info("Update will preflight");
                    Base::CStepTimer preflightTimer("player preflight + prepare transition");
                    // Natural transition - don't allow streaming
                    {
                        Base::CStepTimer timer("player preflightNextDream");
                        m_nextDreamDecision = m_playlistManager->preflightNextDream(false);
                    }
                    if (!m_nextDreamDecision)
                        m_nextTransitionPreflight = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    
                    if (m_nextDreamDecision) {
                        if (m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless) {
                            prepareSeamlessTransition();
                        } else if (m_nextDreamDecision->transition == PlaylistManager::TransitionType::StandardCrossfade) {
                            prepareCrossfadeTransition();
                        }
                    }
                }
            }
            
            if (m_isTransitioning) {
                UpdateTransition(m_TimelineTime);
            }
            
            if (m_nextDreamDecision) {
                if (m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless) {
                    if (m_currentClip && m_currentClip->HasFinished()) {
                        g_Log->Info("PND : Launching on finished current");
                        PlayNextDream();
                        // We need to update the clip here since we switched it! There is
                        // none if the playlist changed under the transition.
                        if (m_currentClip)
                            m_currentClip->Update(m_TimelineTime, freezePlayback);
                    }
                } else if (m_nextDreamDecision->transition == PlaylistManager::TransitionType::StandardCrossfade) {
                    //
                    // Not while a crossfade is already running: a playlist switch keeps
                    // its decision until its crossfade ends, and starting the natural one
                    // on top restarted the fade, snapping back to the old dream (#826).
                    if (m_currentClip && m_currentClip->IsFadingOut() && !m_isTransitioning) {
                        g_Log->Info("PND : Standard crossfading");
                        PlayNextDream();
                    } else if (m_currentClip && m_currentClip->HasFinished() && !m_isTransitioning) {
                        // Safety catch: clip finished without proper fading
                        g_Log->Error("Clip finished without fading out state, forcing transition");
                        PlayNextDream();
                    }
                }
            }
        }
    }
    
    if (m_nextClip) {
        // While waiting for a SEAMLESS swap the next clip is not rendered
        // (see RenderFrame) and must not advance its playback either — if we
        // Update() it every tick, its decoder queue drains and by swap time
        // the first frame popped is not frame 0. With hw decode this produces
        // a visible forward jump at the swap; with sw decode the decoder
        // can't keep up so the bug is masked. The decoder thread keeps
        // running and fills the queue up to its backpressure cap regardless,
        // so the queue is fully buffered at swap time ready to pop frame 0.
        const bool waitingForSeamless = m_nextDreamDecision &&
            m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless;

        if (!m_nextClip->HasFinished() && !waitingForSeamless) {
            // Don't consume frames from m_nextClip until the crossfade has started —
            // same reasoning as the seamless guard above. The decoder fills the queue
            // to the backpressure cap; playback then starts from near frame 0 rather
            // than mid-stream after the preload period drains the buffer.
            if (m_nextClip->IsBuffering() || m_isTransitioning) {
                Base::CStepTimer timer("player next clip Update");
                m_nextClip->Update(m_TimelineTime, freezePlayback);
            }
        }

        // A seek target that finished without ever playing (no frames at the seek point)
        // never stops buffering, so the pending seek would block every transition and the
        // current dream would freeze on its last frame (client#775). Drop it and carry on.
        if (m_pendingSeekCrossfade && m_nextClip->HasFinished() && !m_isTransitioning) {
            g_Log->Warning("Seek target %s finished before it started; keeping %s",
                           m_nextClip->GetClipMetadata().dreamData.uuid.c_str(),
                           m_currentClip ? m_currentClip->GetClipMetadata().dreamData.uuid.c_str() : "nothing");
            m_pendingSeekCrossfade = false;
            destroyClipAsync(std::move(m_nextClip));
            m_nextClip = nullptr;
            NoteContentSettled();
        }

        // A preloaded file is opened on the decoder thread (client#804), so a missing
        // or corrupt one fails after PreloadClip has returned. Leave the same state a
        // failed PreloadClip leaves: no next clip and no preload in progress. A
        // transition or pending seek already under way handles its own failure.
        if (m_nextClip && !m_isTransitioning && !m_pendingSeekCrossfade &&
            m_nextClip->IsPreloadFailed()) {
            g_Log->Error("Preloaded clip %s failed to open; dropping it",
                         m_nextClip->GetClipMetadata().dreamData.uuid.c_str());
            destroyClipAsync(std::move(m_nextClip));
            m_nextClip = nullptr;
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID.clear();
        }

        // Check if pending seek crossfade can now start (next clip finished buffering)
        if (m_pendingSeekCrossfade && m_nextClip && !m_nextClip->IsBuffering() && !freezePlayback) {
            g_Log->Info("Pending seek crossfade: next clip ready, starting transition");
            m_pendingSeekCrossfade = false;
            m_isTransitioning = true;
            m_transitionStartTime = m_TimelineTime;
            
            // Now start the fade out on current clip
            if (m_currentClip) {
                float currentFadeIn = m_currentClip->m_FadeInSeconds;
                m_currentClip->SetTransitionLength(currentFadeIn, m_transitionDuration);
                m_currentClip->FadeOut(m_TimelineTime);
            }
        }
    }
    
    // Make sure we are :
    // - either logged in, or in offline mode
    // - have a playlist ready before going in
//    if ((EDreamClient::IsLoggedIn() /*|| g_Client->IsMultipleInstancesMode()*/ ) && m_hasStarted) {
//        if (!m_currentClip && m_isFirstPlay) {
//            g_Log->Info("PND : First play");
//            PlayNextDream();
//        }
//    }
    
    if (m_currentClip && m_currentClip->m_Alpha == 0.0f && m_currentClip->m_FadeInSeconds == 0.f) {
        g_Log->Info("Fixing null alpha");
        m_currentClip->m_Alpha = 1.0f;
    }
    
    // Debug code for transitions when needed
    /*
    if (m_currentClip) {
        g_Log->Info("RENDER Current: alpha=%.3f, fadeOut=%.1f, finished=%d",
                     m_currentClip->m_Alpha,
                     m_currentClip->m_FadeOutSeconds,
                     m_currentClip->HasFinished());
    }

    if (m_nextClip) {
        g_Log->Info("RENDER Next: alpha=%.3f, fadeIn=%.1f",
                     m_nextClip->m_Alpha,
                     m_nextClip->m_FadeInSeconds);
    }*/
    
    LogHeartbeat(du->spRenderer);

    Base::CStepTimer renderTimer("player RenderFrame");
    bool drew = RenderFrame(du->spRenderer);

    return drew;
}

void CPlayer::MaybeTestStall()
{
    using clock = std::chrono::steady_clock;
    static const int stallMs = []() {
        const char* env = std::getenv("INFINIDREAM_TEST_STALL_MS");
        return env ? std::atoi(env) : 0;
    }();
    if (stallMs <= 0)
        return;
    static const std::chrono::milliseconds every = []() {
        const char* env = std::getenv("INFINIDREAM_TEST_STALL_EVERY_MS");
        const int value = env ? std::atoi(env) : 0;
        return std::chrono::milliseconds(value > 0 ? value : 5000);
    }();
    static auto next = clock::now() + every;
    const auto now = clock::now();
    if (now < next)
        return;
    next = now + every;
    const auto end = now + std::chrono::milliseconds(stallMs);
    while (clock::now() < end)
    {
    }
    g_Log->Info("TestStall ms=%d", stallMs);
}

void CPlayer::UpdateDisplayFps(const DisplayOutput::spCDisplayOutput& display)
{
    // Detected refresh rate of the first display's monitor; 60 if it can't be detected
    // (e.g. no XRandR). Used for the late-tick threshold and Linux's FpsCap.
    const double hz = display ? display->RefreshRateHz() : 0.0;
    m_DisplayFps = hz > 0.0 ? hz : 60.0;
}

void CPlayer::LogHeartbeat(const DisplayOutput::spCRenderer& renderer)
{
    using clock = std::chrono::steady_clock;
    using ms = std::chrono::duration<double, std::milli>;

    const auto now = clock::now();
    const bool firstTick = m_HeartbeatLastTick == clock::time_point{};
    const double tickMs = firstTick ? 0.0 : ms(now - m_HeartbeatLastTick).count();
    m_HeartbeatLastTick = now;
    if (firstTick)
        m_HeartbeatLastLog = now;
    ++m_HeartbeatTicks;
    m_HeartbeatSumTickMs += tickMs;
    m_HeartbeatMaxTickMs = std::max(m_HeartbeatMaxTickMs, tickMs);
    // A tick over 1.5 display intervals means at least one vsync was missed.
    if (m_DisplayFps > 0.0 && tickMs > 1500.0 / m_DisplayFps)
    {
        ++m_HeartbeatLateTicks;
        ++m_LateTicksTotal;
        // With step timing on (client#798), mark each late tick so the slow
        // steps logged just before it can be matched to it.
        if (Base::StepTimingEnabled())
            g_Log->Info("Late tick ms=%.1f display_fps=%.1f", tickMs, m_DisplayFps);
    }

    // Every 60 s normally; the test harness (client#733) asks for 1 s to catch hangs quickly.
    static const std::chrono::seconds interval = []() {
        const char* env = std::getenv("INFINIDREAM_HEARTBEAT_SECONDS");
        const int seconds = env ? std::atoi(env) : 0;
        return std::chrono::seconds(seconds > 0 ? seconds : 60);
    }();
    if (now - m_HeartbeatLastLog < interval)
        return;

    const auto describeClip = [](const ContentDecoder::spCClip& clip) -> std::string {
        if (!clip)
            return "-";
        const auto decoder = clip->GetDecoder();
        const char* state = clip->IsRebuffering() ? "rebuffering"
                            : clip->IsBuffering() ? "buffering"
                                                  : "playing";
        return string_format("%s frame=%u/%u queue=%u %s discarded=%u short=%u rebuffers=%u speed=%.2f",
                             clip->GetClipMetadata().dreamData.uuid.c_str(),
                             clip->GetCurrentFrameIdx(), clip->GetFrameCount(),
                             decoder ? decoder->QueueLength() : 0, state,
                             clip->GetFramesDiscarded(), clip->GetFramesShort(),
                             clip->GetRebufferCount(), clip->GetPlaybackSpeed());
    };

    // GPU time of the last frame measured, against the 1000 / display_fps ms budget; -1 if
    // the renderer can't measure it. The caller's renderer: Renderer() would take
    // m_displayListMutex under m_UpdateMutex.
    const float gpuMs = renderer ? renderer->GetGPUFrameTimeMs() : -1.0f;
    // The client's CPU time per frame since the last heartbeat (SetHeartbeatCpu and
    // AddHeartbeatFrameCost); -1 when it reported none.
    const double frameMs =
        m_HeartbeatFrameCosts ? m_HeartbeatFrameMsSum / m_HeartbeatFrameCosts : -1.0;
    const double hudMs =
        m_HeartbeatFrameCosts ? m_HeartbeatHudMsSum / m_HeartbeatFrameCosts : -1.0;

    g_Log->Info("Heartbeat ticks=%u tick_ms=%.1f avg_tick_ms=%.1f max_tick_ms=%.1f late_ticks=%u clamped_ticks=%u lost_ms=%.0f display_fps=%.1f gpu_ms=%.2f "
                "cpu=%d cpu_total=%d cores=%d cpu_frame_ms=%.2f hud_ms=%.2f timeline=%.3f paused=%d "
                "buffering_pause=%d transitioning=%d pending_seek_crossfade=%d preloading=%d current=%s next=%s",
                m_HeartbeatTicks, tickMs, m_HeartbeatTicks ? m_HeartbeatSumTickMs / m_HeartbeatTicks : 0.0,
                m_HeartbeatMaxTickMs, m_HeartbeatLateTicks, m_HeartbeatClampedTicks,
                m_HeartbeatLostMs, m_DisplayFps, gpuMs,
                m_HeartbeatCpuApp.load(), m_HeartbeatCpuTotal.load(), m_HeartbeatCores.load(), frameMs, hudMs,
                m_TimelineTime, m_bPaused ? 1 : 0,
                m_PausedForBuffering ? 1 : 0, m_isTransitioning ? 1 : 0, m_pendingSeekCrossfade ? 1 : 0, IsPreloading() ? 1 : 0,
                describeClip(m_currentClip).c_str(), describeClip(m_nextClip).c_str());

    m_HeartbeatLastLog = now;
    m_HeartbeatTicks = 0;
    m_HeartbeatSumTickMs = 0.0;
    m_HeartbeatMaxTickMs = 0.0;
    m_HeartbeatLateTicks = 0;
    m_HeartbeatClampedTicks = 0;
    m_HeartbeatLostMs = 0.0;
    m_HeartbeatFrameMsSum = 0.0;
    m_HeartbeatHudMsSum = 0.0;
    m_HeartbeatFrameCosts = 0;
}

bool CPlayer::RenderFrame(DisplayOutput::spCRenderer renderer) {
    // A clip gets the display's size when it's created; keep the playing ones up
    // to date so the Preserve Aspect Ratio bars follow a window resize (#973).
    // The bars are FrameDisplay's on Linux only: on macOS the view is itself the
    // 16:9 box, and on Windows the renderer's viewport is. There this keeps
    // FrameDisplay from adding bars of its own for a size the display no longer has.
    if (const auto display = renderer ? renderer->Display() : nullptr)
    {
        if (m_currentClip)
            m_currentClip->SetDisplaySize(display->Width(), display->Height());
        if (m_nextClip)
            m_nextClip->SetDisplaySize(display->Width(), display->Height());
    }
    if (m_isTransitioning && m_currentClip && m_nextClip) {
        double transitionProgress = (m_TimelineTime - m_transitionStartTime) / m_transitionDuration;
        float currentAlpha = 1.0f - static_cast<float>(transitionProgress);
        float nextAlpha = static_cast<float>(transitionProgress);

        bool drew = m_currentClip->DrawFrame(renderer, currentAlpha);

        // Somehow sometimes we reach here with no m_nextClip, not 100% clear why
        if (m_nextClip) {
           drew |= m_nextClip->DrawFrame(renderer, nextAlpha);
        } else {
            g_Log->Error("Render frame has null nextClip despite checking for it earlier");
        }
        return drew;
    } else if (m_currentClip) {
        return m_currentClip->DrawFrame(renderer);
    }
    return false;
}

ContentDecoder::sClipMetadata CPlayer::ClipMetadataFor(const std::shared_ptr<const Cache::Dream>& dream,
                                                      const std::string& path) const
{
    ContentDecoder::sClipMetadata metadata{path, m_PerceptualFPS / dream->activityLevel, *dream};
    // No file and no prefetched link: the decoder fetches the link on its own thread
    // before opening. Fetching it here blocked the render thread (#913).
    if (path.empty())
        metadata.resolvePath = [uuid = dream->uuid] { return EDreamClient::GetDreamDownloadLink(uuid); };
    return metadata;
}

bool CPlayer::PlayClip(const std::shared_ptr<const Cache::Dream>& dream, double _startTime, int64_t _seekFrame, bool isTransition)
{
    if (!dream) {
        g_Log->Error("Attempted to play a null dream");
        return false;
    }
    
    auto du = m_displayUnits[0];
    int32_t displayMode = g_Settings()->Get("settings.player.DisplayMode", 2);
    
    auto path = dream->getCachedPath();

    if (path.empty()) {
        // Try streamingUrl that's been prefetched
        path = dream->getStreamingUrl();

        if (path.empty())
            g_Log->Warning("No cached file or streaming link for %s (Player:PlayClip)",
                           dream->uuid.c_str());
    }

    Base::CStepTimer newClipTimer("player PlayClip new CClip");
    auto newClip = std::make_shared<ContentDecoder::CClip>(
        ClipMetadataFor(dream, path),
        du->spRenderer, displayMode, du->spDisplay->Width(),
        du->spDisplay->Height());
    newClipTimer.Stop();
    
    // Update internal decoder fps counter
    m_DecoderFps = m_PerceptualFPS / dream->activityLevel;

    Base::CStepTimer startTimer("player PlayClip clip Start");
    if (!newClip->Start(_seekFrame))
        return false;
    startTimer.Stop();
    
    newClip->SetStartTime(_startTime);
    
    if (m_isFirstPlay || !isTransition) {
        // Start the asynchronous destruction of the current clip
        if (m_currentClip) {
            destroyClipAsync(std::move(m_currentClip));
        }
        
        m_currentClip = newClip;
        m_isTransitioning = false;
        m_LastSettledClip = newClip;
        NoteContentSettled();

        g_Log->Info("Dream changed, syncing state to server");
        EDreamClient::SendStateUpdate();
    } else if (isTransition) {
        if (m_nextClip) {
            destroyClipAsync(std::move(m_nextClip));
        }
        m_nextClip = newClip;
    }

    m_isFirstPlay = false;

    // Verify what this does
    // m_PlayCond.notify_all();
    return true;
}


void CPlayer::PlayNextDream(bool quickFade) {
    if (!m_playlistManager) return;
    Base::CStepTimer playNextTimer("player PlayNextDream");

    // After leaving a clip, retry deferred MP4 deletes that were blocked while decoding.
    FlushPendingVideoInvalidations();
    
    // For user-forced transitions, we don't use the preflight decision
    if (quickFade) {
        // Force a quick transition
        StartTransition();
        if (m_currentClip) {
            m_currentClip->SetTransitionLength(5.0f, 1.0f);
        }
        
        // User-initiated quick fade - allow streaming
        auto nextDecision = m_playlistManager->preflightNextDream(true);
        if (nextDecision) {
            PlayClip(nextDecision->dream, m_TimelineTime, -1, true);
            m_playlistManager->moveToNextDream(*nextDecision);
            
            if (m_nextClip) {
                m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
            }
        }
        return;
    }
    
    // Use existing preflight decision if we have one
    if (m_nextDreamDecision) {
        if (m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless) {
            // For seamless, next clip should already be prepared
            if (m_nextClip) {
                g_Log->Info("Executing seamless transition now");

                // Transfer frame continuity before destroying old clip
                if (m_currentClip && m_nextClip) {
                    auto currentDisplay = m_currentClip->GetFrameDisplay();
                    auto nextDisplay = m_nextClip->GetFrameDisplay();
                    if (currentDisplay && nextDisplay) {
                        nextDisplay->InheritFramesFrom(currentDisplay.get());
                        g_Log->Info("Inherited frames for seamless transition");
                    }
                }
                
                destroyClipAsync(std::move(m_currentClip));

                m_currentClip = m_nextClip;
                m_nextClip = nullptr;
                m_LastSettledClip = m_currentClip;
                NoteContentSettled();

                m_currentClip->SetStartTime(m_TimelineTime);
                m_currentClip->SetTransitionLength(0.0, 0.0);
                m_currentClip->ResetFinished();

                auto nextDream = m_playlistManager->moveToNextDream(*m_nextDreamDecision);

                // Outgoing clip is tearing down; retry deferred video invalidations.
                FlushPendingVideoInvalidations();

                g_Log->Info("Seamless transition complete, syncing state to server");
                EDreamClient::SendStateUpdate();
                m_nextDreamDecision = std::nullopt;
                
                if (!nextDream) {
                    g_Log->Error("Failed to move to next dream during seamless transition - playlist may have changed");
                    // Fall back to standard playback
                    m_currentClip = nullptr;
                    m_nextClip = nullptr;
                    m_PreloadingNextClip = false;
                    m_PreloadingDreamUUID = "";
                    return;
                }
                
                m_PreloadingNextClip = false;
                m_PreloadingDreamUUID = "";
            }
        } else {
            // Standard transition
            g_Log->Info("Regular transitionning");

            StartTransition();
            
            if (m_nextClip && m_nextClip->IsPreloadComplete()) {
                // Double check for frames before proceeding
                uint32_t queueLength = m_nextClip->GetDecoder()->QueueLength();
                if (queueLength < 5) {
                    g_Log->Warning("Next clip marked as preloaded but has only %d frames, pausing for more frames",
                                 queueLength);
                    // Force back into buffering state
                    //m_nextClip->SetBufferingState(BufferingState::Buffering);
                    return;  // Don't proceed with the transition yet
                }
                
                g_Log->Info("Starting preloaded clip with %d frames", queueLength);
                
                // Set the start time for the preloaded clip
                m_nextClip->SetStartTime(m_TimelineTime);
                // The fade length was chosen at preflight from the outgoing
                // clip; also keep it within half of the incoming one.
                m_transitionDuration = std::fmax(
                    m_nextClip->ClampFadeToLength(m_transitionDuration), kMinFadeSeconds);
                m_nextClip->SetTransitionLength(m_transitionDuration, NaturalFadeSeconds(m_nextClip));
                m_nextClip->ResetFinished();
                
                m_nextClip->StartPlayback(0);
            } else {
                // Fallback to direct load if preloading didn't complete
                g_Log->Info("Fallback as we didn't preload fully");
                PlayClip(m_nextDreamDecision->dream, m_TimelineTime, -1, true);
                if (m_nextClip)
                    m_nextClip->SetTransitionLength(m_transitionDuration, NaturalFadeSeconds(m_nextClip));
            }
            
            auto nextDream = m_playlistManager->moveToNextDream(*m_nextDreamDecision);
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID = "";

            if (!nextDream) {
                g_Log->Error("Failed to move to next dream during standard transition - playlist may have changed");
                // Clean up any partially loaded clips
                m_nextClip = nullptr;
            } else {
                g_Log->Info("Standard transition complete, syncing state to server");
                EDreamClient::SendStateUpdate();
            }
        }
        m_nextDreamDecision = std::nullopt;
    } else {
        // No preflight decision, get one now (fallback case)
        // Natural transition - don't allow streaming
        auto nextDecision = m_playlistManager->preflightNextDream(false);
        if (nextDecision) {
            m_transitionDuration = NaturalFadeSeconds(m_currentClip);
            StartTransition();
            PlayClip(nextDecision->dream, m_TimelineTime, -1, true);
            if (m_nextClip)
                m_nextClip->SetTransitionLength(m_transitionDuration, NaturalFadeSeconds(m_nextClip));
            m_playlistManager->moveToNextDream(*nextDecision);
            g_Log->Info("Fallback transition complete, syncing state to server");
            EDreamClient::SendStateUpdate();
        }
    }
}


void CPlayer::SyncClipRate(const ContentDecoder::spCClip& clip)
{
    if (!clip)
        return;
    // UpdatePlaybackRate also re-anchors m_EndTime to the new rate, otherwise the
    // wallclock deadline baked in at clip start would fire on the original schedule
    // while frames crawl at the new rate — stranding the fade-out trigger ahead of the
    // preflight trigger and producing a black screen.
    clip->UpdatePlaybackRate(m_PerceptualFPS / clip->GetClipMetadata().dreamData.activityLevel,
                             m_TimelineTime);
}

void CPlayer::MultiplyPerceptualFPS(const double _multiplier){
    SetPerceptualFPS(m_PerceptualFPS.load() * _multiplier);
}

void CPlayer::SetPerceptualFPS(const double _fps){

    m_PerceptualFPS = ClampPerceptualFPS(_fps);

    reader_lock l(m_UpdateMutex);

    if (m_currentClip) {
        SyncClipRate(m_currentClip);
        m_DecoderFps = m_currentClip->GetClipMetadata().decodeFps;
    }
    // The next clip took its rate when it was preloaded, usually just after the current
    // one started, and may already be playing in a crossfade. Without this it plays at
    // the old speed all the way through (#833).
    if (m_nextClip && m_nextClip != m_currentClip)
        SyncClipRate(m_nextClip);
}

// Getters for both perceptual FPS and true decoder FPS
double CPlayer::GetPerceptualFPS() {
    return m_PerceptualFPS;
}

double CPlayer::GetDecoderFPS() {
    return m_DecoderFps;
}

void CPlayer::PlayDreamNow(std::string_view _uuid, int64_t frameNumber,
                           std::string_view endReason) {
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    const std::string uuid(_uuid);
    auto dream = cm.hasDream(uuid) ? cm.getDream(uuid) : nullptr;

    if (dream && dream->isCached())
    {
        ApplyPreparedDream(dream, frameNumber, endReason);
        return;
    }

    std::scoped_lock taskLock(m_backgroundTaskMutex);
    m_backgroundTasks.emplace_back(std::async(std::launch::async,
        [this, uuid, frameNumber, dream,
         endReason = std::string(endReason)]() mutable {
            auto preparedDream = std::move(dream);
            if (!preparedDream)
            {
                EDreamClient::FetchDreamMetadata(uuid);
                Cache::CacheManager::getInstance().reloadMetadata(uuid);
                preparedDream = Cache::CacheManager::getInstance().getDream(uuid);
            }

            if (!preparedDream)
            {
                g_Log->Error("Can't get dream metadata, aborting PlayDreamNow");
                NoteContentSettled();
                return;
            }

            const auto path = EDreamClient::GetDreamDownloadLink(preparedDream->uuid);
            if (path.empty() || m_shutdownFlag.load())
            {
                NoteContentSettled();
                return;
            }

            EnqueuePreparedDream(std::move(preparedDream), path, frameNumber,
                                 std::move(endReason));
        }));
}

void CPlayer::ApplyPreparedDream(
    const std::shared_ptr<const Cache::Dream>& dream, int64_t frameNumber,
    std::string_view endReason)
{
    if (!dream)
        return;

    // A seek at or past the end finds no frames, so the clip would never start (client#775).
    // Start a little before the end instead, so the end of the dream still plays.
    constexpr int64_t kMinFramesAfterSeek = 15;
    if (frameNumber > 0 && dream->frames > 0 && frameNumber > dream->frames - kMinFramesAfterSeek)
    {
        const int64_t clamped = std::max<int64_t>(0, dream->frames - kMinFramesAfterSeek);
        g_Log->Warning("Seek to frame %lld of %s is past its last %lld frames (%d in all); using %lld",
                       static_cast<long long>(frameNumber), dream->uuid.c_str(),
                       static_cast<long long>(kMinFramesAfterSeek), dream->frames,
                       static_cast<long long>(clamped));
        frameNumber = clamped;
    }

    writer_lock lock(m_UpdateMutex);
    m_nextDreamDecision = std::nullopt;

    // Keep playlist position coherent when the selected dream belongs to it.
    m_playlistManager->getDreamByUUID(dream->uuid);

    if (m_nextClip)
    {
        destroyClipAsync(std::move(m_nextClip));
        m_nextClip = nullptr;
    }

    m_isTransitioning = false;
    // A crossfade it interrupts may have begun fading the current clip: it plays on
    // until this dream is ready, and the crossfade to it starts the fade again.
    CancelCurrentFadeOut();
    m_PreloadingNextClip = false;
    m_PreloadingDreamUUID.clear();
    m_transitionDuration = 1.0f;
    // With nothing playing there's nothing to crossfade from: play the dream as the
    // current clip. As a pending seek it would wait for good, since only the update of a
    // current clip starts one (as after ReleaseClips, when a content move fails).
    const bool crossfade = m_currentClip != nullptr;
    m_pendingSeekCrossfade = crossfade;

    if (PlayClip(dream, m_TimelineTime, frameNumber, crossfade))
    {
        MarkPlayEnd(endReason);
        if (auto& clip = crossfade ? m_nextClip : m_currentClip)
            clip->SetTransitionLength(1.0f, NaturalFadeSeconds(clip));
    }
    else
    {
        m_pendingSeekCrossfade = false;
        NoteContentSettled();
    }
}

std::string CPlayer::GetPlaylistName() const
{
    return m_playlistManager->getPlaylistName();
}

bool CPlayer::SetPlaylist(const std::string& playlistUUID, bool fetchPlaylist = true,
                          std::shared_ptr<const PreparedPlaylist> prepared) {
    // Reset any pending transition decision
    m_nextDreamDecision = std::nullopt;

    if (!m_playlistManager->initializePlaylist(playlistUUID, fetchPlaylist, std::move(prepared))) {
        g_Log->Error("Failed to set playlist with UUID: %s", playlistUUID.c_str());
        NoteContentSettled();
        return false;
    }
    
    // Ensure m_hasStarted is set
    m_hasStarted = true;
    
    // Start playing the first dream if not already playing
    if (!m_currentClip) {
        m_isFirstPlay = true;  // Reset the first play flag when setting a new playlist
        
        g_Log->Info("Grabing new next decision in set playlist");
        auto nextDecision = m_playlistManager->preflightNextDream();
        if (nextDecision) {
            // Load the clip directly without transition
            if (PlayClip(nextDecision->dream, m_TimelineTime, -1, false)) {
                m_playlistManager->moveToNextDream(*nextDecision);
                
                // Explicitly set the fade-in and fade-out lengths
                if (m_currentClip) {
                    const float fade = NaturalFadeSeconds(m_currentClip);
                    m_currentClip->SetTransitionLength(fade, fade);
                }

                g_Log->Info("Playlist changed, syncing state to server");
                EDreamClient::SendStateUpdate();
                return true;
            }
        }
        
        PlayNextDream();
    } else {
        // Current clip is playing, preflight the next dream for smooth transition
        g_Log->Info("Current clip playing, preflighting next dream for new playlist");
        auto nextDecision = m_playlistManager->preflightNextDream();

        // Proactively prepare the next clip so the transition does not block on network I/O
        // when the first dream of the new playlist is not cached. This keeps the current
        // clip playing while the next one is being fetched/decoded.
        // Use a local copy to avoid racing with other threads that may reset m_nextDreamDecision.
        if (nextDecision) {
            g_Log->Info("Preloading next clip for playlist switch");

            // A switch during a crossfade can't fade to a third dream: there are
            // only two pipelines. Keep whichever of the two clips is more on
            // screen and fade from it, so the picture jumps by at most half.
            // Past halfway, finish the crossfade at once: the incoming clip
            // becomes current. That also avoids fading from the outgoing clip
            // in its last seconds, which ran out before the new fade ended and
            // cut to the new dream. (mock-server playlist_interrupt_test.py)
            if (m_isTransitioning && m_nextClip && m_currentClip) {
                const double progress = std::clamp(
                    (m_TimelineTime - m_transitionStartTime) / m_transitionDuration, 0.0, 1.0);
                const bool promote = progress >= 0.5 && m_nextClip->HasStartedPlaying();
                g_Log->Info("Playlist switch interrupted crossfade %s -> %s at %.0f%%: fading from %s",
                            m_currentClip->GetClipMetadata().dreamData.uuid.c_str(),
                            m_nextClip->GetClipMetadata().dreamData.uuid.c_str(),
                            progress * 100.0, promote ? "incoming" : "outgoing");
                if (promote) {
                    destroyClipAsync(std::move(m_currentClip));
                    m_currentClip = std::move(m_nextClip);
                    m_nextClip = nullptr;
                    m_isTransitioning = false;
                    // It's fully on screen now; don't let its own fade-in dim it.
                    m_currentClip->m_FadeInSeconds = 0.f;
                    m_currentClip->m_Alpha = 1.0f;
                    m_currentClip->m_LastCalculatedAlpha = 1.0f;
                    m_LastSettledClip = m_currentClip;
                    NoteContentSettled();
                    FlushPendingVideoInvalidations();
                    // The outgoing dream played to its end; the switch ends this one.
                    ReportPlayback();
                }
            }

            if (m_nextClip) {
                destroyClipAsync(std::move(m_nextClip));
                m_nextClip = nullptr;
            }
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID.clear();

            m_nextDreamDecision = nextDecision;
            RequestPreloadClip(nextDecision->dream, false);
            if (m_nextClip)
                m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
        }
    }

    return true;
}


bool CPlayer::SetPlaylistAtDream(const std::string& playlistUUID, const std::string& dreamUUID, bool fetchPlaylist,
                                 std::shared_ptr<const PreparedPlaylist> prepared) {
    // Reset any pending transition decision
    m_nextDreamDecision = std::nullopt;
    
    // First, set the new playlist
    if (!m_playlistManager->initializePlaylist(playlistUUID, fetchPlaylist, std::move(prepared))) {
        g_Log->Error("Failed to set playlist with UUID: %s", playlistUUID.c_str());
        NoteContentSettled();
        return false;
    }

    // Now, try to position the playlist at the specified dream
    auto optionalDream = m_playlistManager->getDreamByUUID(dreamUUID);
    // An uncached dream can't be resumed on a full or unwritable disk, where nothing
    // streamed can be saved: start with a cached one instead. Resuming it anyway left
    // the player waiting on a dream it could never open (#903). (Out of quota, the
    // resumed dream is still streamed, as before: #666, #725.)
    if (optionalDream && optionalDream->dream &&
        optionalDream->dream->getCachedPath().empty() &&
        !Cache::CacheManager::getInstance().isStorageWritable()) {
        g_Log->Warning("Can't resume %s: it isn't cached and the disk can't be written; starting with a cached dream",
                       dreamUUID.c_str());
        optionalDream.reset();
    }
    if (!optionalDream) {
        g_Log->Error("Dream with UUID %s not found in playlist %s defaulting to the first dream", dreamUUID.c_str(), playlistUUID.c_str());
        
        if (!m_currentClip) {
            m_isFirstPlay = true;  // Reset the first play flag when setting a new playlist
            
            // Get the first dream directly instead of using PlayNextDream()
            auto nextDecision = m_playlistManager->preflightNextDream();
            if (nextDecision) {
                // Load the clip directly without transition
                if (PlayClip(nextDecision->dream, m_TimelineTime, -1, false)) {
                    m_playlistManager->moveToNextDream(*nextDecision);
                    
                    // Explicitly set the fade-in and fade-out lengths
                    if (m_currentClip) {
                        const float fade = NaturalFadeSeconds(m_currentClip);
                        m_currentClip->SetTransitionLength(fade, fade);
                    }
                    return true;
                }
            }

            // Fallback (maybe not needed)
            PlayNextDream();
        }
        return true;
    }

    m_isFirstPlay = true;  // Treat this as a first play to avoid transition

    int64_t seekFrame;
    seekFrame = (int64_t)g_Settings()->Get(
        "settings.content.last_played_frame", uint64_t{});

    // Sanity check the resume position. A saved last_played_frame may be negative,
    // stale, hand-edited, wrapped (the uint32_t wrap from a previous VAAPI PTS bug),
    // or simply past the clip's real end — the frame index can reach or overrun the
    // end at high playback speeds. A negative seek or one past EOF hangs the decoder:
    // it decodes no frames and never starts. Anything we can't trust restarts the
    // dream from the beginning, which costs the user their position but always plays.
    //
    // Two bounds, because neither covers the other. The dream's own frame count is
    // the tight one, but it's server metadata: it's 0 when the payload omits it, so
    // an absolute "no clip is remotely this long" bound has to apply unconditionally
    // as well. Note we can't use the decoder's frame count here — it's unreliable for
    // streamed clips.
    constexpr int64_t kMaxReasonableFrame = 24LL * 3600 * 60; // 24h @ 60fps
    const int64_t dreamFrames = optionalDream->dream ? (int64_t)optionalDream->dream->frames : 0;

    if (seekFrame < 0 || seekFrame > kMaxReasonableFrame) {
        g_Log->Warning("Resume frame %lld is out of any sane range; restarting from the beginning",
                       (long long)seekFrame);
        seekFrame = 0;
    } else if (dreamFrames > 0 && seekFrame >= dreamFrames) {
        // Metadata can also under-report the real length (a re-encode, an fps
        // mismatch), so restart rather than clamping to the last frame: resuming to a
        // single frame that immediately skips on is worse than starting the dream over.
        g_Log->Warning("Resume frame %lld past end of %s (length %lld); restarting from the beginning",
                       (long long)seekFrame, optionalDream->dream->uuid.c_str(),
                       (long long)dreamFrames);
        seekFrame = 0;
    }

    // If we've reached here, the playlist is set and positioned at the correct dream
    // Now we can start playing this dream
    StartTransition();
    if (PlayClip(optionalDream->dream, m_TimelineTime, seekFrame)) {
        if (m_currentClip) {
            m_currentClip->SetResumeTime(m_TimelineTime);
            const float fade = NaturalFadeSeconds(m_currentClip);
            m_currentClip->SetTransitionLength(fade, fade);
        }
        return true;
    }
    return false;
   
}


void CPlayer::ResetPlaylist() {
    // Called from the render thread (the reset_playlist command, the N key). Fetching
    // and parsing the default playlist can wait on the server, so do both here and
    // let the player thread only apply the result, as play_playlist does (#916).
    std::scoped_lock taskLock(m_backgroundTaskMutex);
    m_backgroundTasks.emplace_back(std::async(std::launch::async, [this]() {
        if (m_shutdownFlag.load() || g_NetworkManager->IsAborted())
            return;
        g_Log->Info("Resetting playlist: preparing the default playlist");
        const bool offline = IsOfflineMode();
        if (!offline && !EDreamClient::FetchPlaylist(""))
        {
            g_Log->Error("Failed to fetch the default playlist; keeping the current one");
            return;
        }
        auto prepared = m_playlistManager->preparePlaylist("", offline);
        if (!prepared && !offline)
        {
            g_Log->Error("Failed to prepare the default playlist; keeping the current one");
            return;
        }
        // Offline, a failed parse still goes ahead: the player thread then falls back
        // to the offline playlist, which reads only the cache.
        EnqueuePlaylistChange("", std::move(prepared), "reset_playlist");
    }));
}

// MARK: - Transition
void CPlayer::StartTransition()
{
    if (m_isFirstPlay) {
        m_isFirstPlay = false;
        return;  // Don't start a transition for the first play
    }

    if (m_nextDreamDecision &&
           m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless) {
       g_Log->Info("Skipping crossfade for seamless transition");
       return;
    }

    m_isTransitioning = true;
    m_transitionStartTime = m_TimelineTime;
    
    // Check if the next clip is ready or still preloading
    if (m_PreloadingNextClip && !m_nextClip) {
        g_Log->Info("Next clip still preloading, transition will wait for it to complete");
        return; // Let IsAnyClipBuffering handle the pause
    }
    
    
    // Verify if the nextclip is the correct one
    bool plannedTransition = (m_nextDreamDecision && m_nextClip &&
                             m_nextClip->GetClipMetadata().dreamData.uuid == m_nextDreamDecision->dream->uuid);

    
    if (!plannedTransition && m_nextClip && m_nextClip != m_currentClip) {
        g_Log->Info("Destroying previous next clip during transition start");
        destroyClipAsync(std::move(m_nextClip));
        m_nextClip = nullptr;  // We'll set this again when we have the correct next clip ready
    } else {
        g_Log->Info("Preloaded clip is the correct one, using for transition");
    }
}

void CPlayer::UpdateTransition(double currentTime)
{
    if (!m_isTransitioning) return;

    // The outgoing clip's FadeOut() deadline is set once, when the fade starts, but
    // the crossfade ends it: it's drawn at the crossfade's alpha and dropped when the
    // crossfade completes. So keep the deadline past the crossfade's end. Every wait
    // below (a video link being fetched, a decoder opening, an incoming clip buffering)
    // pushes m_transitionStartTime on, and the deadline passed during the wait; and even
    // without one, the clip's Update came a frame before the crossfade's last. Either
    // way the outgoing clip was marked finished with frames still queued, and froze;
    // a command then started its next fade from that frozen frame (#1070). Its frames
    // still end it if they run out first (#890).
    struct HoldOutgoingFade {
        CPlayer& p;
        double now;
        ~HoldOutgoingFade() {
            if (p.m_isTransitioning && p.m_currentClip && !p.m_currentClip->HasFinished())
                p.m_currentClip->EndNoSoonerThan(
                    std::max(p.m_transitionStartTime + p.m_transitionDuration, now) + 1.0);
        }
    } holdOutgoingFade{*this, currentTime};

    // A transition can be requested before an asynchronous preload completes.
    // Never let its timer retire the outgoing clip until a replacement exists.
    // If preparation failed, cancel the transition and keep the current clip
    // visible.
    if (!m_nextClip)
    {
        if (m_PreloadingNextClip)
        {
            m_transitionStartTime = currentTime;
            return;
        }

        g_Log->Warning("Cancelling transition because no replacement clip is available");
        NoteContentSettled();
        m_isTransitioning = false;
        CancelCurrentFadeOut();
        m_pendingSeekCrossfade = false;
        m_nextDreamDecision = std::nullopt;
        return;
    }

    if (m_nextClip->IsPreloadFailed())
    {
        g_Log->Warning("Cancelling transition because replacement decoder failed to open");
        NoteContentSettled();
        destroyClipAsync(std::move(m_nextClip));
        m_nextClip = nullptr;
        m_isTransitioning = false;
        CancelCurrentFadeOut();
        m_pendingSeekCrossfade = false;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID.clear();
        m_nextDreamDecision = std::nullopt;
        return;
    }

    // Opening the decoder is not enough to begin a transition. Wait until it
    // has buffered frames, then start its playback clock and anchor it to the
    // current timeline before allowing the crossfade timer to advance.
    if (!m_nextClip->HasStartedPlaying())
    {
        if (!m_nextClip->IsPreloadComplete())
        {
            m_transitionStartTime = currentTime;
            return;
        }

        m_nextClip->SetStartTime(currentTime);
        m_nextClip->ResetFinished();
        if (!m_nextClip->StartPlayback(0))
        {
            g_Log->Warning("Cancelling transition because replacement playback could not start");
            NoteContentSettled();
            m_isTransitioning = false;
            CancelCurrentFadeOut();
            m_nextDreamDecision = std::nullopt;
            return;
        }
        m_transitionStartTime = currentTime;
    }

    double transitionProgress = (currentTime - m_transitionStartTime) / m_transitionDuration;

    bool nextClipBuffering = (m_nextClip && m_nextClip->IsBuffering());

    // Log a crossfade that's held partway, or whose progress goes back, which
    // shows on screen as the new dream snapping back to the old one. The mock
    // server's slow_link_test.py checks for these.
    if (m_FadeTrackedClip.lock() != m_nextClip) {
        m_FadeTrackedClip = m_nextClip;
        m_FadeMaxProgress = 0.0;
        m_FadeHoldLogged = false;
        m_FadeFrozenLogged = false;
    }
    const std::string fadeTarget = m_nextClip->GetClipMetadata().dreamData.uuid;
    if (transitionProgress < m_FadeMaxProgress - 0.05) {
        g_Log->Warning("Crossfade to %s went back from %.0f%% to %.0f%%", fadeTarget.c_str(),
                       m_FadeMaxProgress * 100.0, std::max(0.0, transitionProgress) * 100.0);
        m_FadeMaxProgress = std::max(0.0, transitionProgress);
    }
    m_FadeMaxProgress = std::max(m_FadeMaxProgress, std::min(transitionProgress, 1.0));
    if (nextClipBuffering && transitionProgress > 0.01 && !m_FadeHoldLogged) {
        g_Log->Info("Crossfade to %s held at %.0f%%: incoming clip is buffering",
                    fadeTarget.c_str(), transitionProgress * 100.0);
        m_FadeHoldLogged = true;
    } else if (!nextClipBuffering) {
        m_FadeHoldLogged = false;
    }

    // While the incoming clip is buffering, hold the crossfade where it is.
    // Before it has drawn anything that's 0, which keeps the outgoing clip
    // fully visible (snapping to a buffering replacement shows a black frame).
    // Partway through the fade it's wherever the fade had got to: resetting
    // to 0 there snapped back to the old dream and then faded in again once
    // the new one refilled.
    if (nextClipBuffering) {
        const double held = std::clamp(transitionProgress, 0.0, 1.0);
        m_transitionStartTime = currentTime - held * m_transitionDuration;
        return;
    }

    // The incoming clip can draw, so its fade-in starts now.
    if (m_LastSettledClip.lock() != m_nextClip) {
        m_LastSettledClip = m_nextClip;
        m_FadeDrawStart = currentTime;
        NoteContentSettled();
    }
    // An outgoing clip that ran out of frames keeps drawing its last one, so the fade
    // goes on from that frozen frame. Ending the fade here cut straight to the new
    // dream, e.g. when it took longer to buffer than the old one had left (#890).
    if (m_currentClip && m_currentClip->HasFinished() && transitionProgress < 0.95 &&
        !m_FadeFrozenLogged) {
        g_Log->Info("Crossfade to %s continues from the last frame at %.0f%%: outgoing clip %s finished",
                    fadeTarget.c_str(), std::max(0.0, transitionProgress) * 100.0,
                    m_currentClip->GetClipMetadata().dreamData.uuid.c_str());
        m_FadeFrozenLogged = true;
    }

    // If we have preflight decision and it's seamless, but we're transitioning,
    // that means it was interrupted - convert to quick fade
    if (m_nextDreamDecision &&
        m_nextDreamDecision->transition == PlaylistManager::TransitionType::Seamless) {
        g_Log->Info("Seamless transition was interrupted, converting to quick fade");
        m_transitionDuration = 1.0f;
        m_nextDreamDecision = std::nullopt;
    }
    

    if (transitionProgress >= 1.0) {
        // Transition complete
        g_Log->Info("Crossfade to %s done: %.2fs of %.2fs", fadeTarget.c_str(),
                    currentTime - m_FadeDrawStart, m_transitionDuration);
        m_isTransitioning = false;
        m_pendingSeekCrossfade = false;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID = "";
        
        // Start the asynchronous destruction of the current clip
        if (m_currentClip) {
            destroyClipAsync(std::move(m_currentClip));
        }
        
        m_currentClip = m_nextClip;

        // Outgoing clip is tearing down; retry deferred video invalidations.
        FlushPendingVideoInvalidations();
        
        if (m_currentClip) {
            // Transition already handled the fade-in visually, so disable the clip's internal
            // fade-in to avoid a brief dark flash caused by the clip's secondsIn calculation
            // being slightly behind due to decoder startup delay
            m_currentClip->m_FadeInSeconds = 0.f;
            m_currentClip->m_Alpha = 1.0f;
            m_currentClip->m_LastCalculatedAlpha = 1.0f;
            
            bool isJumpTransition = !m_nextDreamDecision.has_value();
            
            if (isJumpTransition) {
                double clipStartTime = m_currentClip->GetStartTime();
                double timeDelta = m_transitionStartTime - clipStartTime;
                if (std::abs(timeDelta) > 0.01) {
                    m_currentClip->SetStartTime(m_transitionStartTime);
                }
            }
        }
        
        // A playlist switch preloads its first dream and starts this transition
        // directly, without going through PlayNextDream, so its decision has not
        // been committed yet. Commit it now that the clip is on screen, or the
        // playlist stays unstarted at position 0 and the next preflight replays
        // the same dream (#705). Other paths commit and clear the decision
        // before the transition starts, so a leftover decision for a different
        // dream (e.g. Previous during a pending preflight) is ignored.
        if (m_nextDreamDecision && m_nextDreamDecision->dream && m_currentClip &&
            m_currentClip->GetClipMetadata().dreamData.uuid == m_nextDreamDecision->dream->uuid) {
            m_playlistManager->moveToNextDream(*m_nextDreamDecision);
        }

        m_nextClip = nullptr;
        m_transitionDuration = NaturalFadeSeconds();
        m_nextDreamDecision = std::nullopt;  // Clear any pending decision
        
        // Sync state to server after transition completes
        EDreamClient::SendStateUpdate();
    } else if (!m_nextClip) {
        // If we don't have a next clip yet, try to get one
        // Natural transition fallback - don't allow streaming
        auto nextDecision = m_playlistManager->preflightNextDream(false);
        if (nextDecision) {
            // We're in mid-transition without a next clip, must be user/network forced
            // Always use quick crossfade
            PlayClip(nextDecision->dream, currentTime, -1, true);
            if (m_nextClip) {
                // Use quick fade for interrupted transitions
                m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
                m_playlistManager->moveToNextDream(*nextDecision);
            }
        }
        // tmp
        /*PlayClip(nextDecision->dream, currentTime, -1, true);
        if (m_nextClip) {
            // Use quick fade for interrupted transitions
            m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
            m_playlistManager->moveToNextDream(*nextDecision);
        }
        if (nextDecision) {
            if (!nextDream->uuid.empty()) {
                // We may need to prefetch the url, if so, do it all in a thread
                if (!nextDream->isCached() && nextDream->getStreamingUrl().empty()) {
                    std::thread([this, &currentTime, nextDream]{
                        auto path = EDreamClient::GetDreamDownloadLink(nextDream->uuid);
                        nextDream->setStreamingUrl(path);

                        PlayClip(nextDream, currentTime, -1, true);  // The true flag indicates this is for transition
                        if (m_nextClip) {
                            m_nextClip->SetTransitionLength(m_transitionDuration, 5.0f);
                        }
                    }).detach();
                } else {
                    PlayClip(nextDream, currentTime, -1, true);  // The true flag indicates this is for transition
                    if (m_nextClip) {
                        m_nextClip->SetTransitionLength(m_transitionDuration, 5.0f);
                    }
                }
            }
        }*/
    }
}

// We maintain an array of dreams that have been downvoted this session
// This is used to make sure we don't add them to our history and we don't
// mistakenly try to play a deleted dream (and crash)
void CPlayer::MarkForDeletion(std::string_view _uuid)
{
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    if (!cm.isUUIDEvicted(std::string(_uuid))) {
        g_Log->Debug("Evicting UUID: %s", _uuid);
        cm.addEvictedUUID(std::string(_uuid));
    }
}

void CPlayer::TryCancelPreloadForUuid(const std::string& uuid)
{
    // Must not block: invalidateVideo can run under InitializePlaylist's writer_lock.
    // try_lock on a mutex this thread already owns is undefined, so skip on the
    // player thread. A preload we can't drop plays the old file once at most.
    if (std::this_thread::get_id() == m_updateThreadId) {
        return;
    }
    writer_lock l(m_UpdateMutex, std::try_to_lock);
    if (!l.owns_lock()) {
        return;
    }
    if (!m_nextClip) {
        return;
    }
    if (m_nextClip->GetClipMetadata().dreamData.uuid != uuid) {
        return;
    }
    g_Log->Info("TryCancelPreloadForUuid: dropping next clip for %s", uuid.c_str());
    if (m_nextClip->GetClipMetadata().path.substr(0, 4) == "http") {
        m_nextClip->GetDecoder()->signalShutdown();
    }
    destroyClipAsync(std::move(m_nextClip));
    m_nextClip = nullptr;
    m_PreloadingNextClip = false;
    m_PreloadingDreamUUID = "";
    m_nextDreamDecision = std::nullopt;
}

void CPlayer::FlushPendingVideoInvalidations()
{
    // Caller holds m_UpdateMutex (Update / PlayNextDream / transition), so read
    // the clips directly; re-locking here would self-deadlock.
    std::unordered_set<std::string> openUuids;
    if (m_currentClip) {
        openUuids.insert(m_currentClip->GetClipMetadata().dreamData.uuid);
    }
    if (m_nextClip) {
        openUuids.insert(m_nextClip->GetClipMetadata().dreamData.uuid);
    }

    Cache::CacheManager::getInstance().flushPendingVideoInvalidations(openUuids);
}

void CPlayer::SkipToNext(std::string_view endReason)
{
    g_Log->Info("Next");

    // Below the download minimum, or with a disk that can't be written, don't stream
    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
    bool canStream = cm.canStream();

    if (!canStream) {
        g_Log->Info("Can't stream (quota too low or disk can't be written), using cache-only mode for Next");
    }

    // Get the next dream decision - use forceNext=true to advance even in repeat mode
    auto nextDecision = m_playlistManager->preflightNextDream(canStream, true);
    if (!nextDecision) {
        g_Log->Error("No next dream available");
        NoteContentSettled();
        return;
    }

    // Check if we are cached or not
    bool isDreamCached = !nextDecision->dream->getCachedPath().empty();
    g_Log->Info("Next dream %s is %scached",
              nextDecision->dream->uuid.c_str(),
              isDreamCached ? "" : "not ");

    if (!isDreamCached) {
        if (!canStream) {
            g_Log->Warning("Next dream is not cached and quota is too low, cannot stream");
            NoteContentSettled();
            return;
        }
        g_Log->Info("Next dream is not cached, will try loading and playing immediately");
        // Record the move as the cached path does. PlayDreamNow only sets the
        // position, so without this the dream never enters the play history
        // and later nexts skip or repeat dreams (client#771).
        m_playlistManager->moveToNextDream(*nextDecision);
        PlayDreamNow(nextDecision->dream->uuid, -1, endReason);
        return;
    }

    // Swapping clips: hold m_UpdateMutex like Update does, since SendPing reads
    // m_currentClip/m_nextClip from the socket thread. Released before
    // SendStateUpdate, whose ping reads under it.
    writer_lock lock(m_UpdateMutex);
    
    // If already transitioning, change the target
    if (m_isTransitioning && m_nextClip) {
        g_Log->Info("Skip during transition - changing target destination");
        // Clear any stale preflight decision
        m_nextDreamDecision = std::nullopt;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID = "";
        // Set short transition duration for quick fade
        m_transitionDuration = 1.0f;
        
        // Save the current transition progress
        double currentProgress = (m_TimelineTime - m_transitionStartTime) / m_transitionDuration;
        
        // Destroy the current target clip
        destroyClipAsync(std::move(m_nextClip));
        m_nextClip = nullptr;
        
        // For cached dreams, we can use the synchronous approach (it's fast)
            // Make sure current clip fades out properly
            if (m_currentClip) {
                float currentFadeIn = m_currentClip->m_FadeInSeconds;
                m_currentClip->SetTransitionLength(currentFadeIn, 1.0f);
                m_currentClip->FadeOut(m_TimelineTime);  // Trigger the fade out
            }
            
            if (PlayClip(nextDecision->dream, m_TimelineTime, -1, true))
                MarkPlayEnd(endReason);
            m_playlistManager->moveToNextDream(*nextDecision);
            
            if (m_nextClip) {
                m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
                
                // Maintain visual continuity
                if (currentProgress > 0.1) {
                    m_nextClip->m_Alpha = static_cast<float>(currentProgress);
                }
            }
             return;
        
    }
    
    
    // For cached dreams, use synchronous approach
        // Clear any stale preflight decision before starting new transition
        m_nextDreamDecision = std::nullopt;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID = "";

        // Set short transition duration for quick fade
        m_transitionDuration = 1.0f;
        StartTransition();
        
        // Set current clip to fade out during the transition
        if (m_currentClip) {
            float currentFadeIn = m_currentClip->m_FadeInSeconds;
            m_currentClip->SetTransitionLength(currentFadeIn, 1.0f);  // 1 second fade out to match transition
            m_currentClip->FadeOut(m_TimelineTime);  // Trigger the fade out
        }

        if (PlayClip(nextDecision->dream, m_TimelineTime, -1, true))
            MarkPlayEnd(endReason);
        m_playlistManager->moveToNextDream(*nextDecision);

        if (m_nextClip) {
            m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
        }

        g_Log->Info("User skip to next, syncing state to server");
        lock.unlock();
        EDreamClient::SendStateUpdate();
        return;
    
}

void CPlayer::ReturnToPrevious()
{
    auto previousDream = m_playlistManager->getPreviousDream();
    if (!previousDream) {
        // Empty playlist, or the dream before has no record yet (#914).
        g_Log->Warning("No previous dream to return to");
        NoteContentSettled();
        return;
    }

    bool isDreamCached = !previousDream->getCachedPath().empty();
    if (!isDreamCached) {
        // Check quota before allowing streaming
        Cache::CacheManager& cm = Cache::CacheManager::getInstance();
        if (!cm.canStream()) {
            g_Log->Warning("Previous dream is not cached, and it can't be streamed (quota or disk)");
            NoteContentSettled();
            return;
        }
        g_Log->Info("Previous dream is not cached, will try loading and playing immediately");
        PlayDreamNow(previousDream->uuid, -1, "previous");
        return;
    }

    // Swapping clips: hold m_UpdateMutex like Update does, since SendPing reads
    // m_currentClip/m_nextClip from the socket thread. Released before
    // SendStateUpdate, whose ping reads under it.
    writer_lock lock(m_UpdateMutex);
    
    if (m_isTransitioning && m_nextClip) {
        g_Log->Info("Previous during transition - changing target");
        
        // Save the current transition progress
        double currentProgress = (m_TimelineTime - m_transitionStartTime) / m_transitionDuration;
        
        // Destroy the current target clip
        destroyClipAsync(std::move(m_nextClip));
        m_nextClip = nullptr;
        
        // Create a new target clip
        if (PlayClip(previousDream, m_TimelineTime, -1, true))
            MarkPlayEnd("previous");

        if (m_nextClip) {
            m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));

            // Maintain visual continuity
            if (currentProgress > 0.1) {
                m_nextClip->m_Alpha = static_cast<float>(currentProgress);
            }
        }

        g_Log->Info("User skip to previous during transition, syncing state to server");
        lock.unlock();
        EDreamClient::SendStateUpdate();
        return;
    }

    m_transitionDuration = 1.0f;
    StartTransition();
    if (PlayClip(previousDream, m_TimelineTime, -1, true))
        MarkPlayEnd("previous");
    if (m_nextClip)
        m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));

    g_Log->Info("User skip to previous, syncing state to server");
    lock.unlock();
    EDreamClient::SendStateUpdate();
}

void CPlayer::RepeatClip()
{
    writer_lock lock(m_UpdateMutex);  // swaps clips; see ReturnToPrevious
    m_transitionDuration = 1.0f;
    auto currentDream = m_playlistManager->getCurrentDream();
    StartTransition();
    PlayClip(currentDream, m_TimelineTime, -1, true);
    m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
}

void CPlayer::SkipForward(float _seconds)
{
    if (!m_currentClip) return;
    
    // Disable jump feature during seek crossfade transitions (but allow during regular playlist transitions)
    // Seek crossfades are detected by: pending flag OR (transitioning with 1s duration and no preflight decision)
    bool isSeekCrossfade = m_pendingSeekCrossfade || 
                           (m_isTransitioning && m_transitionDuration == 1.0f && !m_nextDreamDecision);
    if (isSeekCrossfade) {
        g_Log->Info("Jump feature disabled during seek crossfade transition");
        return;
    }
    
    float absSeconds = std::abs(_seconds);
    
    // During a transition, we have a "from" dream (m_currentClip) and "to" dream (m_nextClip)
    // The displayed timecode shows the "to" dream position during transition
    // For J (backward): if in transition, check "to" dream's position to decide if we go to "from" dream
    // For L (forward): use the "to" dream to calculate position
    
    // Helper lambda to start a crossfade seek transition within the same dream
    // This keeps the current video playing while fading to the new time position
    // The actual crossfade starts when the target clip finishes buffering
    // endReason applies when the seek lands in a different dream; a seek
    // within the current dream continues its play.
    auto startSeekCrossfade = [this](const Cache::Dream* dream, int64_t seekFrame,
                                     std::string_view endReason) {
        g_Log->Info("Preparing crossfade seek to frame %lld in dream %s", 
                    seekFrame, dream->uuid.c_str());

        // A dream with no cached file and no streaming link yet would make PlayClip
        // ask the server for the link here on the render thread (#917). Get it on a
        // background task instead; ApplyPreparedDream then does the same crossfade
        // seek on the player thread.
        if (dream->getCachedPath().empty() && dream->getStreamingUrl().empty()) {
            g_Log->Info("Getting the streaming link for %s before seeking",
                        dream->uuid.c_str());
            auto target = std::make_shared<const Cache::Dream>(*dream);
            std::scoped_lock taskLock(m_backgroundTaskMutex);
            m_backgroundTasks.emplace_back(std::async(std::launch::async,
                [this, target = std::move(target), seekFrame,
                 endReason = std::string(endReason)]() mutable {
                    const auto path = EDreamClient::GetDreamDownloadLink(target->uuid);
                    if (path.empty() || m_shutdownFlag.load()) {
                        g_Log->Error("No streaming link for %s; not seeking",
                                     target->uuid.c_str());
                        NoteContentSettled();
                        return;
                    }
                    EnqueuePreparedDream(std::move(target), path, seekFrame,
                                         std::move(endReason));
                }));
            return;
        }
        
        // Cancel any ongoing transition/preload
        if (m_isTransitioning && m_nextClip) {
            destroyClipAsync(std::move(m_nextClip));
            m_nextClip = nullptr;
        }
        m_isTransitioning = false;
        CancelCurrentFadeOut();  // as in ApplyPreparedDream
        m_nextDreamDecision = std::nullopt;
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID = "";
        
        // Set up transition parameters (but don't start yet - wait for clip to buffer)
        m_transitionDuration = 1.0f;
        m_pendingSeekCrossfade = true;  // Will start transition when next clip is ready
        
        // Create the new clip at the target position (it will start buffering).
        // `dream` may point at a clip-owned Dream that isn't in the cache map, so
        // wrap it in a non-owning shared_ptr: PlayClip copies the Dream synchronously
        // and never outlives this call, so no ownership transfer is needed.
        PlayClip(std::shared_ptr<const Cache::Dream>(std::shared_ptr<void>{}, dream), m_TimelineTime, seekFrame, true);
        if (m_nextClip) {
            m_nextClip->SetTransitionLength(1.0f, NaturalFadeSeconds(m_nextClip));
            if (m_currentClip &&
                m_currentClip->GetClipMetadata().dreamData.uuid == m_nextClip->GetClipMetadata().dreamData.uuid) {
                std::scoped_lock lock(m_playReportMutex);
                m_seekClip = m_nextClip;
            } else {
                MarkPlayEnd(endReason);
            }
        }
    };
    
    // Check if skipping backward (J key)
    if (_seconds < 0) {
        // Determine which clip's position to check based on transition state
        ContentDecoder::spCClip referenceClip = (m_isTransitioning && m_nextClip) ? m_nextClip : m_currentClip;
        const auto& refMetadata = referenceClip->GetCurrentFrameMetadata();
        
        double refFps = referenceClip->GetClipMetadata().dreamData.getFps();
        
        double currentTimeInRefClip = refMetadata.frameIdx / refFps;
        
        if (currentTimeInRefClip <= absSeconds) {
            // We're within the first N seconds - jump to previous dream
            // During transition: "previous" is the "from" dream (m_currentClip)
            // Not transitioning: "previous" is from playlist
            const Cache::Dream* targetDream = nullptr;
            // Keeps a playlist-sourced dream alive for the duration of this scope
            // (getPreviousDream returns an owning handle); unused for the clip-owned case.
            std::shared_ptr<const Cache::Dream> targetDreamHold;

            if (m_isTransitioning && m_nextClip) {
                // During transition, go back to the "from" dream (m_currentClip)
                targetDream = &m_currentClip->GetClipMetadata().dreamData;
                g_Log->Info("Skip backward during transition - going back to 'from' dream");
            } else {
                // Not transitioning, go to playlist's previous dream
                targetDreamHold = m_playlistManager->getPreviousDream();
                targetDream = targetDreamHold.get();
            }
            
            if (targetDream) {
                bool isDreamCached = !targetDream->getCachedPath().empty();
                if (!isDreamCached) {
                    Cache::CacheManager& cm = Cache::CacheManager::getInstance();
                    if (!cm.canStream()) {
                        g_Log->Warning("Target dream is not cached, and it can't be streamed (quota or disk)");
                        // Fall back to crossfade seek to start of current dream
                        const Cache::Dream* currentDream = &referenceClip->GetClipMetadata().dreamData;
                        startSeekCrossfade(currentDream, 0, "backward");
                        return;
                    }
                }
                
                // Calculate seek frame: (absSeconds - currentTimeInRefClip) from the end of the target dream
                double targetFps = targetDream->getFps();
                double offsetFromEnd = absSeconds - currentTimeInRefClip;
                int64_t seekFrame = targetDream->frames - static_cast<int64_t>(offsetFromEnd * targetFps);
                seekFrame = std::max(seekFrame, static_cast<int64_t>(0));
                
                g_Log->Info("Skip backward at %.1fs - crossfade to target dream at frame %lld (%.1fs from end)",
                            currentTimeInRefClip, seekFrame, offsetFromEnd);
                
                // Use crossfade transition to the previous dream
                startSeekCrossfade(targetDream, seekFrame, "backward");
                EDreamClient::SendStateUpdate();
                return;
            }
        }
        
        // Normal backward skip within current clip - use crossfade
        const Cache::Dream* currentDream = &referenceClip->GetClipMetadata().dreamData;
        int64_t currentFrame = static_cast<int64_t>(refMetadata.frameIdx);
        int64_t seekFrame = currentFrame + static_cast<int64_t>(_seconds * refFps);
        seekFrame = std::max(seekFrame, static_cast<int64_t>(0));
        
        g_Log->Info("Skip backward %.1fs - crossfade from frame %lld to frame %lld", 
                    absSeconds, currentFrame, seekFrame);
        startSeekCrossfade(currentDream, seekFrame, "backward");
        return;
    }
    
    // Check if skipping forward (L key)
    if (_seconds > 0) {
        // During transition, use the "to" dream (m_nextClip) for forward skip
        ContentDecoder::spCClip targetClip = m_isTransitioning && m_nextClip ? m_nextClip : m_currentClip;
        const auto& toMetadata = targetClip->GetCurrentFrameMetadata();
        
        double toFps = targetClip->GetClipMetadata().dreamData.getFps();
        
        double currentTimeInToClip = toMetadata.frameIdx / toFps;
        uint32_t framesRemaining = toMetadata.maxFrameIdx > toMetadata.frameIdx ? 
                                   toMetadata.maxFrameIdx - toMetadata.frameIdx : 0;
        double timeRemaining = framesRemaining / toFps;
        
        if (toMetadata.maxFrameIdx > 0 && timeRemaining <= _seconds) {
            // We're within the last N seconds of the target dream - jump to next dream
            // Seek position: (absSeconds - timeRemaining) from the start of next dream
            
            // Get the next dream decision
            Cache::CacheManager& cm = Cache::CacheManager::getInstance();
            bool canStream = cm.canStream();
            auto nextDecision = m_playlistManager->preflightNextDream(canStream, true);
            
            if (nextDecision && nextDecision->dream) {
                bool isDreamCached = !nextDecision->dream->getCachedPath().empty();
                if (!isDreamCached && !canStream) {
                    g_Log->Warning("Next dream is not cached, and it can't be streamed (quota or disk)");
                    // Crossfade to end of current clip
                    const Cache::Dream* currentDream = &targetClip->GetClipMetadata().dreamData;
                    int64_t nearEndFrame = toMetadata.maxFrameIdx - static_cast<int64_t>(0.5 * toFps);
                    nearEndFrame = std::max(nearEndFrame, static_cast<int64_t>(0));
                    startSeekCrossfade(currentDream, nearEndFrame, "forward");
                    return;
                }
                
                // Calculate seek frame: (absSeconds - timeRemaining) from start of next dream
                double nextFps = nextDecision->dream->getFps();
                double offsetFromStart = absSeconds - timeRemaining;
                int64_t seekFrame = static_cast<int64_t>(offsetFromStart * nextFps);
                
                g_Log->Info("Skip forward (%.1fs remaining in %s) - crossfade to next dream at frame %lld (%.1fs from start)",
                            timeRemaining, 
                            m_isTransitioning ? "to-clip" : "current",
                            seekFrame, offsetFromStart);
                
                // Use crossfade transition to the next dream
                startSeekCrossfade(nextDecision->dream.get(), seekFrame, "forward");
                m_playlistManager->moveToNextDream(*nextDecision);
                EDreamClient::SendStateUpdate();
                return;
            }
            
            // Fallback to original behavior if we couldn't get next dream
            SkipToNext("forward");
            return;
        }
        
        // Normal forward skip within the target clip - use crossfade
        const Cache::Dream* currentDream = &targetClip->GetClipMetadata().dreamData;
        int64_t currentFrame = static_cast<int64_t>(toMetadata.frameIdx);
        int64_t seekFrame = currentFrame + static_cast<int64_t>(_seconds * toFps);
        
        // Clamp to not go past end
        if (toMetadata.maxFrameIdx > 0) {
            seekFrame = std::min(seekFrame, static_cast<int64_t>(toMetadata.maxFrameIdx));
        }
        
        g_Log->Info("Skip forward %.1fs - crossfade from frame %lld to frame %lld", 
                    _seconds, currentFrame, seekFrame);
        startSeekCrossfade(currentDream, seekFrame, "forward");
        return;
    }
}

const ContentDecoder::sClipMetadata*
CPlayer::GetCurrentPlayingClipMetadata() const
{
    reader_lock l(m_UpdateMutex);
    // During transition, use next clip metadata (the new dream)
    if (m_isTransitioning && m_nextClip)
        return &m_nextClip->GetClipMetadata();
    if (!m_currentClip)
        return nullptr;
    return &m_currentClip->GetClipMetadata();
}
std::optional<CPlayer::PlayingDream> CPlayer::CopyCurrentPlayingDream() const
{
    reader_lock l(m_UpdateMutex);
    // During transition, use next clip metadata (the new dream)
    const auto& clip = (m_isTransitioning && m_nextClip) ? m_nextClip : m_currentClip;
    if (!clip)
        return std::nullopt;
    const Cache::Dream& dream = clip->GetClipMetadata().dreamData;
    return PlayingDream{dream.uuid, dream.getFps()};
}
std::optional<ContentDecoder::sFrameMetadata> CPlayer::CopyCurrentFrameMetadata() const
{
    reader_lock l(m_UpdateMutex);
    // During transition, use next clip metadata (the new dream)
    if (m_isTransitioning && m_nextClip)
        return m_nextClip->CopyCurrentFrameMetadata();
    if (!m_currentClip)
        return std::nullopt;
    return m_currentClip->CopyCurrentFrameMetadata();
}

const ContentDecoder::sFrameMetadata* CPlayer::GetCurrentFrameMetadata() const
{
    reader_lock l(m_UpdateMutex);
    // During transition, use next clip metadata (the new dream)
    if (m_isTransitioning && m_nextClip)
        return &m_nextClip->GetCurrentFrameMetadata();
    if (!m_currentClip)
        return nullptr;
    return &m_currentClip->GetCurrentFrameMetadata();
}

double CPlayer::GetCurrentClipElapsedTime() const
{
    reader_lock l(m_UpdateMutex);
    // During transition, use next clip (the new dream), otherwise use current clip
    if (m_isTransitioning && m_nextClip) {
        return m_TimelineTime - m_nextClip->GetStartTime();
    }
    if (!m_currentClip)
        return 0.0;
    return m_TimelineTime - m_currentClip->GetStartTime();
}

// MARK: - Transitions
bool CPlayer::shouldPrepareTransition(const ContentDecoder::spCClip& clip) const {
    if (!clip) return false;

    const auto& metadata = clip->GetCurrentFrameMetadata();

    // Make sure the clip is properly loaded before we look for transition
    if (metadata.maxFrameIdx <= 0) {
        return false;
    }

    // Mirror the fade-out predicate in CClip::Update so the preflight trigger
    // and the fade-out trigger can never disagree. Both are wallclock-based:
    //   framesLeft/decodeFps = wallclock seconds to play remaining frames at
    //                         the current rate
    //   m_EndTime - timeline  = wallclock deadline baked in at clip start (or
    //                         overwritten by FadeOut / UpdatePlaybackRate)
    uint32_t framesRemaining = metadata.maxFrameIdx - metadata.frameIdx;
    double decodeFps = clip->GetClipMetadata().decodeFps;
    double framesLeftSeconds = (decodeFps > 0.0)
        ? (framesRemaining / decodeFps)
        : std::numeric_limits<double>::infinity();
    double wallclockLeftSeconds = clip->GetEndTime() - m_TimelineTime;
    double timeRemaining = std::fmin(framesLeftSeconds, wallclockLeftSeconds);

    // Start preparing the transition early enough to preload the next clip
    // (~3s) before the fade begins; never later than the historical 8s.
    return timeRemaining <= std::fmax(8.0, NaturalFadeSeconds(clip) + 3.0);
}

float CPlayer::NaturalFadeSeconds(const ContentDecoder::spCClip& clip) const {
    float fade = kDefaultFadeSeconds;
    if (m_playlistManager) {
        if (auto transitionTime = m_playlistManager->getTransitionTime())
            fade = *transitionTime;
    }
    if (clip)
        fade = clip->ClampFadeToLength(fade);
    return std::fmax(fade, kMinFadeSeconds);
}

void CPlayer::CancelCurrentFadeOut() {
    if (!m_currentClip)
        return;
    m_currentClip->SetTransitionLength(m_currentClip->m_FadeInSeconds,
                                       NaturalFadeSeconds(m_currentClip));
    m_currentClip->CancelFadeOut(m_TimelineTime);
}

void CPlayer::prepareSeamlessTransition() {
    if (!m_playlistManager || !m_nextDreamDecision) return;
    
    // We only want to prepare once
    if (m_nextClip) return;

    // Make sure current clip won't transition
    m_currentClip->SetTransitionLength(0.0, 0.0);

    auto dream = m_nextDreamDecision->dream;
    if (!dream) return;

    RequestPreloadClip(dream, true);
}

void CPlayer::prepareCrossfadeTransition() {
    if (!m_playlistManager || !m_nextDreamDecision) return;
    
    // We only want to prepare once
    if (m_nextClip && m_nextClip->IsPreloadComplete()) {
        g_Log->Info("Already have a preloaded clip ready for transition");
        return;
    }
    
    // Check if we're already preloading
    if (m_PreloadingNextClip) {
        g_Log->Info("Preload already in progress for %s", m_PreloadingDreamUUID.c_str());
        return;
    }
    
    // Decide the crossfade length now, before the fade starts, so the
    // outgoing fade-out and the transition timer agree.
    if (m_currentClip) {
        float currentFadeIn = m_currentClip->m_FadeInSeconds;
        m_transitionDuration = NaturalFadeSeconds(m_currentClip);
        m_currentClip->SetTransitionLength(currentFadeIn, m_transitionDuration);
    }

    auto dream = m_nextDreamDecision->dream;
    if (!dream) return;

    RequestPreloadClip(dream, false);
}

void CPlayer::RequestPreloadClip(
    const std::shared_ptr<const Cache::Dream>& dream, bool seamless)
{
    if (!dream)
        return;

    const auto cachedPath = dream->getCachedPath();
    const auto streamingPath = dream->getStreamingUrl();
    if (!cachedPath.empty() || !streamingPath.empty())
    {
        if (PreloadClip(dream) && seamless && m_nextClip)
            m_nextClip->StartPlayback(0);
        return;
    }

    if (m_PreloadingNextClip && m_PreloadingDreamUUID == dream->uuid)
        return;

    m_PreloadingNextClip = true;
    m_PreloadingDreamUUID = dream->uuid;

    std::scoped_lock taskLock(m_backgroundTaskMutex);
    m_backgroundTasks.emplace_back(std::async(std::launch::async,
        [this, dream, seamless]() {
            const auto path = EDreamClient::GetDreamDownloadLink(dream->uuid);
            if (m_shutdownFlag.load())
                return;
            EnqueuePreparedPreload(dream, path, seamless);
        }));

    g_Log->Info("Fetching video URL for %s transition on a network worker: %s",
                seamless ? "seamless" : "crossfade", dream->uuid.c_str());
}

void CPlayer::ApplyPreparedPreload(
    const std::shared_ptr<const Cache::Dream>& dream,
    const std::string& streamingPath, bool seamless)
{
    writer_lock lock(m_UpdateMutex);

    if (!dream || !m_nextDreamDecision || !m_nextDreamDecision->dream ||
        m_nextDreamDecision->dream->uuid != dream->uuid)
    {
        g_Log->Info("Discarding stale prepared preload result");
        // This fetch was the preload in progress: it's over (#1047).
        if (dream && !m_nextClip && m_PreloadingDreamUUID == dream->uuid)
        {
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID.clear();
        }
        return;
    }

    if (streamingPath.empty())
    {
        g_Log->Error("Failed to get video URL for transition to %s",
                     dream->uuid.c_str());
        if (m_PreloadingDreamUUID == dream->uuid)
        {
            m_PreloadingNextClip = false;
            m_PreloadingDreamUUID.clear();
        }
        return;
    }

    dream->setStreamingUrl(streamingPath);
    if (PreloadClip(dream) && seamless && m_nextClip)
        m_nextClip->StartPlayback(0);
}

bool CPlayer::PreloadClip(const std::shared_ptr<const Cache::Dream>& dream) {
    if (!dream) {
        g_Log->Error("Attempted to preload a null dream");
        return false;
    }
    
    m_PreloadingNextClip = true;
    m_PreloadingDreamUUID = dream->uuid;
    
    auto du = m_displayUnits[0];
    int32_t displayMode = g_Settings()->Get("settings.player.DisplayMode", 2);
    
    auto path = dream->getCachedPath();
    if (path.empty()) {
        // Try streamingUrl that's been prefetched
        path = dream->getStreamingUrl();
        if (path.empty())
            g_Log->Warning("No cached file or streaming link for %s (Player:PreloadClip)",
                           dream->uuid.c_str());
    }

    Base::CStepTimer newClipTimer("player PreloadClip new CClip");
    auto newClip = std::make_shared<ContentDecoder::CClip>(
        ClipMetadataFor(dream, path),
        du->spRenderer, displayMode, du->spDisplay->Width(),
        du->spDisplay->Height());
    newClipTimer.Stop();
    
    // Update internal decoder fps counter
    m_DecoderFps = m_PerceptualFPS / dream->activityLevel;

    // If preload succeeds, set the clip
    Base::CStepTimer preloadTimer("player PreloadClip clip Preload");
    const bool preloaded = newClip->Preload();
    preloadTimer.Stop();
    if (preloaded) {
        m_nextClip = newClip;
        g_Log->Info("Preloading initiated for %s", dream->uuid.c_str());
        return true;
    }
    
    // Failed to preload
    m_PreloadingNextClip = false;
    m_PreloadingDreamUUID = "";
    return false;
}


// MARK: Buffering logic
bool CPlayer::IsAnyClipBuffering() const {
    //reader_lock l(m_UpdateMutex);
    
    // Current clip initial buffering
    if (m_currentClip && m_currentClip->IsBuffering() && !m_currentClip->HasStartedPlaying()) {
        return true;
    }
    
    // Current clip rebuffering
    if (m_currentClip && m_currentClip->IsBuffering() && m_currentClip->HasStartedPlaying()) {
        return true;
    }
    
    // Next clip buffering during transition
    /*if (m_PreloadingNextClip && (m_nextClip == nullptr || !m_nextClip->IsPreloadComplete())) {
        g_Log->Info("Detected pending preload for %s as buffering state",
                   m_PreloadingDreamUUID.c_str());
        return true;
    }*/
    
    return false;
}

void CPlayer::WaitForPreload()
{
    const auto now = std::chrono::steady_clock::now();
    if (!m_preloadWaitStart || m_preloadWaitUuid != m_PreloadingDreamUUID) {
        m_preloadWaitStart = now;
        m_preloadWaitUuid = m_PreloadingDreamUUID;
        g_Log->Info("Waiting for the preload of %s before the next transition",
                    m_PreloadingDreamUUID.c_str());
        return;
    }
    // A preload with no clip is a video link being fetched, and network calls give
    // up well within this. Past it, nothing is coming: carry on without it rather
    // than hold the last frame for good (#1047).
    if (!m_nextClip && now - *m_preloadWaitStart >= kPreloadWithoutClipTimeout) {
        g_Log->Warning("The preload of %s never produced a clip; moving on without it",
                       m_PreloadingDreamUUID.c_str());
        m_PreloadingNextClip = false;
        m_PreloadingDreamUUID.clear();
        m_preloadWaitStart.reset();
    }
}

bool CPlayer::IsPreloading() const {
    if (m_PreloadingNextClip && (m_nextClip == nullptr || !m_nextClip->IsPreloadComplete())) {
        /*g_Log->Info("Detected pending preload for %s as buffering state",
                   m_PreloadingDreamUUID.c_str());*/
        return true;
    }
    
    return false;
}

bool CPlayer::IsStalledAtTransition() const {
    // Unlocked, like IsPreloading() and IsAnyClipBuffering(), which the
    // client reads at the same point in its frame.

    // A crossfade held because the incoming clip ran out of frames.
    if (m_isTransitioning && m_nextClip && m_nextClip->HasStartedPlaying() &&
        m_nextClip->IsBuffering())
        return true;

    if (!m_currentClip || !m_currentClip->HasFinished())
        return false;
    if (IsPreloading())
        return true;
    return m_nextClip && (!m_nextClip->IsPreloadComplete() || m_nextClip->IsBuffering());
}

double CPlayer::GetPlaybackSpeed() const {
    // Unlocked, like IsAnyClipBuffering(). The clip slows itself when its
    // stream can't keep up (client#770).
    return m_currentClip ? m_currentClip->GetPlaybackSpeed() : 1.0;
}

bool CPlayer::IsCurrentClipRebuffering() const {
    // Unlocked, like IsAnyClipBuffering().
    return m_currentClip && m_currentClip->HasStartedPlaying() && m_currentClip->IsBuffering();
}

bool CPlayer::IsPlaybackSlowed() const {
    // During a crossfade the incoming clip counts too: it's the one on its way in.
    if (m_isTransitioning && m_nextClip && m_nextClip->HasStartedPlaying() &&
        m_nextClip->GetPlaybackSpeed() < 1.0)
        return true;
    return GetPlaybackSpeed() < 1.0;
}

bool CPlayer::IsIncomingClipLocal() const {
    // Unlocked, like IsStalledAtTransition().
    return m_nextClip && m_nextClip->GetClipMetadata().dreamData.isCached();
}

bool CPlayer::IsAnyClipStreaming() const {
    // Check if current clip is streaming
    if (m_currentClip) {
        const auto& metadata = m_currentClip->GetClipMetadata();
        if (!metadata.dreamData.streamingUrl.empty()) {
            return true;
        }
    }
    
    // Check if next clip is streaming
    if (m_nextClip) {
        const auto& metadata = m_nextClip->GetClipMetadata();
        if (!metadata.dreamData.streamingUrl.empty()) {
            return true;
        }
    }
    
    // Also return true if we are preloading
    if (m_PreloadingNextClip && (m_nextClip == nullptr || !m_nextClip->IsPreloadComplete())) {
        /*g_Log->Info("Manual transition preloading in progress for %s",
                  m_PreloadingDreamUUID.c_str());*/
        return true;
    }
    
    return false;
}
