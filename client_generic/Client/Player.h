#ifndef _PLAYER_H_
#define _PLAYER_H_

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <optional>
#include <queue>
#include <thread>

#ifdef WIN32
//#include <d3d12.h>
//#include <d3dx12.h>
#endif
#include "ContentDecoder.h"
#include "DisplayOutput.h"
#include "FrameDisplay.h"
#include "Renderer.h"
#include "Playlist.h"
#include "DreamPlaylist.h"
#include "Settings.h"
#include "Singleton.h"
#include "Timer.h"
#include "Clip.h"
#include "PlaylistManager.h"

/**
        CPlayer.
        Singleton class to display decoded video to display.
*/
class CPlayer : public Base::CSingleton<CPlayer>
{
    using sOpenVideoInfo = ContentDecoder::sOpenVideoInfo;
    using sClipMetadata = ContentDecoder::sClipMetadata;

  public:
    typedef enum
    {
        kMDSharedMode,
        kMDIndividualMode,
        kMDSingleScreen
    } MultiDisplayMode;

    std::unique_ptr<PlaylistManager> m_playlistManager;
    double m_TimelineTime;

    void SetOfflineMode(bool offline);
    bool IsOfflineMode() const;
  private:
    std::atomic<bool> m_hasStarted{false};
    
    std::atomic<bool> m_offlineMode{false};
    
    std::atomic<bool> m_shutdownFlag{false};
    std::shared_ptr<std::thread> m_startupThread;
    // Set once startup (or a later playlist change) has queued a playlist for
    // the player thread. A Stop() during startup (Preferences sheet opened right
    // after launch) aborts the startup thread before it queues one; with this
    // still false, ResumeAfterPause() runs startup again (client#893).
    std::atomic<bool> m_playlistQueued{false};
    void LaunchStartupThread();

    enum class PendingCommandType {
        ChangePlaylist,
        PlayDream,
        PlayPreparedDream,
        PreloadPreparedDream,
        InitializePlaylist
    };

    struct PendingCommand {
        PendingCommandType type;
        std::string uuid;
        int64_t frameNumber = -1;
        std::shared_ptr<const Cache::Dream> dream;
        std::string streamingPath;
        bool seamless = false;
        std::string resumeDreamUuid;
        bool offline = false;
        std::string endReason;
        // ChangePlaylist, InitializePlaylist: the playlist already parsed by the
        // caller, if it did that.
        std::shared_ptr<const PreparedPlaylist> preparedPlaylist;
    };

    std::mutex m_pendingCommandMutex;
    std::deque<PendingCommand> m_pendingCommands;
    std::thread::id m_updateThreadId;
    std::mutex m_backgroundTaskMutex;
    std::vector<std::future<void>> m_backgroundTasks;

    void ProcessPendingCommands();
    // Prepares the playlist on the calling thread, so the player thread never
    // parses it or waits on the server for it (#913). Call it off the render thread.
    void EnqueuePlaylistInitialization(std::string playlistUuid,
                                       std::string resumeDreamUuid,
                                       bool offline);
    void EnqueuePreparedDream(std::shared_ptr<const Cache::Dream> dream,
                              std::string streamingPath, int64_t frameNumber,
                              std::string endReason);
    void ApplyPreparedDream(const std::shared_ptr<const Cache::Dream>& dream,
                            int64_t frameNumber, std::string_view endReason);
    void RequestPreloadClip(const std::shared_ptr<const Cache::Dream>& dream,
                            bool seamless);
    void EnqueuePreparedPreload(std::shared_ptr<const Cache::Dream> dream,
                                std::string streamingPath, bool seamless);
    void ApplyPreparedPreload(const std::shared_ptr<const Cache::Dream>& dream,
                              const std::string& streamingPath, bool seamless);
    void ReapBackgroundTasks();
    /// Periodic log line from the render thread: its absence is the hang signal.
    void LogHeartbeat(const DisplayOutput::spCRenderer& renderer);
    void UpdateDisplayFps(const DisplayOutput::spCDisplayOutput& display);
    std::chrono::steady_clock::time_point m_HeartbeatLastTick{};
    std::chrono::steady_clock::time_point m_HeartbeatLastLog{};
    double m_HeartbeatMaxTickMs = 0.0;
    double m_HeartbeatSumTickMs = 0.0;
    uint32_t m_HeartbeatTicks = 0;
    uint32_t m_HeartbeatLateTicks = 0;
    // Late ticks since the player started, for the HUD; never reset.
    std::atomic<uint64_t> m_LateTicksTotal{0};
    uint32_t m_HeartbeatClampedTicks = 0;
    double m_HeartbeatLostMs = 0.0;
    // Atomic: the client also measures once at startup, before the render loop runs.
    std::atomic<int> m_HeartbeatCpuApp{-1};
    std::atomic<int> m_HeartbeatCpuTotal{-1};
    std::atomic<int> m_HeartbeatCores{0};
    double m_HeartbeatFrameMsSum = 0.0;
    double m_HeartbeatHudMsSum = 0.0;
    uint32_t m_HeartbeatFrameCosts = 0;
    /// Spins on the render thread, for testing the counters above (client#733).
    void MaybeTestStall();
    void WaitForBackgroundTasks();
    
    ContentDecoder::spCClip m_currentClip;
    ContentDecoder::spCClip m_nextClip;
    
    bool m_isTransitioning;
    double m_transitionStartTime;
    float m_transitionDuration;
    bool m_isFirstPlay;
    
    // Pending seek crossfade - waiting for next clip to buffer before starting transition
    bool m_pendingSeekCrossfade;

    typedef struct
    {
        DisplayOutput::spCDisplayOutput spDisplay;
        DisplayOutput::spCRenderer spRenderer;
        std::vector<ContentDecoder::spCClip> spClips;
    } DisplayUnit;

    typedef std::vector<std::shared_ptr<DisplayUnit>> DisplayUnitList;
    typedef DisplayUnitList::iterator DisplayUnitIterator;

    std::mutex m_displayListMutex;
    std::atomic<uint32_t> m_OverlayDisplayUnit{0};

    friend class Base::CSingleton<CPlayer>;

    //	Private constructor accessible only to CSingleton.
    CPlayer();

    //	No copy constructor or assignment operator.
    NO_CLASS_STANDARDS(CPlayer);

    DisplayUnitList m_displayUnits;
    Base::CTimer m_Timer;
    // Atomic: the socket thread reads both for its pings (#873).
    std::atomic<double> m_DecoderFps;
    std::atomic<double> m_PerceptualFPS;
    double m_DisplayFps;
    double m_LastFrameRealTime;
    bool m_bFullscreen;
    bool m_InitPlayCounts;
    std::atomic<bool> m_bPaused{false};  // IsPaused() is also called from SendPing
    bool m_UserPaused = false;
    bool m_PausedForBuffering = false;
    /// Windows first-run ImGui wizard: freeze timeline and playlist transitions until "Dream on!".
    std::atomic<bool> m_firstRunWizardPlaybackHold{false};
    
    bool m_PreloadingNextClip = false;
    std::atomic<uint64_t> m_ContentSettledCount{0};
    std::weak_ptr<ContentDecoder::CClip> m_LastSettledClip;  // last clip counted as appearing
    // Crossfade logging for tests (UpdateTransition).
    std::weak_ptr<ContentDecoder::CClip> m_FadeTrackedClip;
    double m_FadeMaxProgress = 0.0;
    bool m_FadeHoldLogged = false;
    bool m_FadeFrozenLogged = false;
    double m_FadeDrawStart = 0.0;  // timeline time the incoming clip first drew
    std::string m_PreloadingDreamUUID;

    Base::CBlockingQueue<std::string> m_NextClipInfoQueue;
    Base::CBlockingQueue<std::string> m_ClipInfoHistoryQueue;
    
    std::mutex m_CurrentClipsMutex;
    //boost::thread* m_pNextClipThread;
    //boost::thread* m_pPlayQueuedClipsThread;

    MultiDisplayMode m_MultiDisplayMode;

    boost::atomic<bool> m_bStarted;

#ifdef SCREEN_SAVER
    // Shared multi-display (screensaver): wall time of last clip advance.
    double m_LastSharedAdvanceTime = -1.0;
    std::mutex m_SharedAdvanceMutex;
#endif

    //	Used to keep track of elapsed time since last frame.
    double m_CapClock;

    mutable std::shared_mutex m_UpdateMutex;
    boost::condition m_PlayCond;

    // The play last reported to the server as "playing", so it can be
    // reported as "finished" once another clip takes over (#691). Tracked by
    // clip rather than uuid so a repeat of the same dream counts as a new
    // play. Guarded by m_playReportMutex: user commands set endReason from
    // the event thread.
    struct PlayReport {
        std::weak_ptr<ContentDecoder::CClip> clip;
        std::string uuid;
        double startTime = 0.0;   // m_TimelineTime when the play began
        double endTime = 0.0;     // m_TimelineTime at the last position seen
        uint32_t frameIdx = 0;    // last position seen while current
        uint32_t frameCount = 0;
        std::string endReason;    // user action that ended it; empty = natural
    };
    std::mutex m_playReportMutex;
    PlayReport m_playReport;
    // Clip created by a seek within the current dream: it continues the
    // current play rather than starting a new one.
    std::weak_ptr<ContentDecoder::CClip> m_seekClip;

    void ReportPlayback();
    void ReportPlaybackEnd(std::string_view reason);
    // Record the user action that is ending the current play, freezing its
    // position at this moment. The first action wins.
    void MarkPlayEnd(std::string_view reason);
    static void SendPlayFinished(const PlayReport& play,
                                 std::string_view defaultReason);
#ifdef WIN32
    // In Control Panel preview mode (/p), Windows passes an existing parent HWND.
    // Outside preview, we create our own top-level windows (potentially one per monitor).
    HWND m_hWnd;              // message window (first created top-level display window)
    HWND m_previewParentHwnd; // Control Panel preview parent window (/p)
    bool m_isScreenSaverRun = false;

  public:
    //	When running as a screensaver, we need to pass this along, as it's
    // already created for us.
    void SetHWND(HWND _hWnd);
    HWND GetHWND(void) { return m_hWnd; }
    HWND GetPreviewParentHWND(void) { return m_previewParentHwnd; }
    void SetIsScreenSaverRun(bool isSaver) { m_isScreenSaverRun = isSaver; }
    bool IsScreenSaverRun() const { return m_isScreenSaverRun; }

  private:
#endif

    /// Shared logged-in path: Hello/quota, server playlist, begin playback (used by startup and sign-in).
    void BootstrapLoggedInPlaylist();

  public:
    void FpsCap(const double _cap);
    bool Startup();
    bool Shutdown(void);
    virtual ~CPlayer();

    const char* Description() { return ("Player"); };

    bool Closed(void)
    {
        DisplayOutput::spCDisplayOutput spDisplay = Display();

        if (spDisplay == nullptr)
        {
            g_Log->Warning("m_spDisplay is nullptr");
            return true;
        }

        return spDisplay->Closed();
    }

    bool BeginFrameUpdate();
    bool EndFrameUpdate();
    bool BeginDisplayFrame(uint32_t displayUnit);
    bool EndDisplayFrame(uint32_t displayUnit, bool drawn = true);
    bool Update(uint32_t displayUnit); //, bool& bPlayNoSheepIntro);
    //bool Update(double _timelineTime);

    bool RenderFrame(DisplayOutput::spCRenderer renderer);
    
    bool HasStarted() { return m_hasStarted; };
    void SetFirstRunWizardPlaybackHold(bool hold)
    {
        m_firstRunWizardPlaybackHold.store(hold, std::memory_order_release);
    }
    bool IsFirstRunWizardPlaybackHold(void) const
    {
        return m_firstRunWizardPlaybackHold.load(std::memory_order_acquire);
    }
    void Start();
    /// Load server playlist and refresh quota (Hello) in the background, after a sign-in.
    void EnsureOnlinePlaybackAfterSignIn();
    /// Called by EDreamClient::DidSignIn on every sign-in (#1082): loads the new account's
    /// Hello and playlist, now or, if the player is stopped or startup hasn't queued a
    /// playlist yet, through startup.
    void LoadAccountAfterSignIn();
    /// After sign-out (#1076): offline mode, and the cache's playlist, filtered for nobody
    /// signed in, in place of the old account's. resume: it was playing before sign-out's
    /// Stop(), so it runs again.
    void PlayCacheAfterSignOut(bool resume);
    /// Filters the current playlist again, keeping the current dream, e.g. when the NSFW
    /// setting changes. In the background: it may ask the server for dream records.
    void ReloadPlaylistInBackground(std::string reason);
    /// Resume after Stop() (e.g. after Preferences sheet). Keeps current clip and playlist;
    /// re-runs startup only if the Stop() cut it short before it queued a playlist.
    void ResumeAfterPause();
    void Stop();
    bool NextClipForPlaying(int32_t _forceNext);
    //void CalculateNextClipThread();
    //void PlayQueuedClipsThread();
    sOpenVideoInfo* GetNextClipInfo();


    int AddDisplay(uint32_t screen, CGraphicsContext _grapicsContext = nullptr,
                   bool _blank = false);

    inline void PlayCountsInitOff() { m_InitPlayCounts = false; };

    void MultiplyPerceptualFPS(const double _multiplier);
    void SetPerceptualFPS(const double _fps);
    double GetPerceptualFPS();
    double GetDecoderFPS();
    inline double GetDisplayFps() const { return m_DisplayFps; }
    /// Frames that missed at least one vsync since the player started.
    inline uint64_t GetLateFrames() const { return m_LateTicksTotal.load(); }
    /// For the heartbeat (client#1067), from the client's render loop: CPU use in % at 100
    /// per busy core, as the HUD shows it (-1 if not measured yet), and the client's own CPU
    /// time for one frame, all of it and the HUD's part, which the heartbeat averages.
    void SetHeartbeatCpu(int appPct, int totalPct, int cores)
    {
        m_HeartbeatCpuApp = appPct;
        m_HeartbeatCpuTotal = totalPct;
        m_HeartbeatCores = cores;
    }
    void AddHeartbeatFrameCost(double frameMs, double hudMs)
    {
        m_HeartbeatFrameMsSum += frameMs;
        m_HeartbeatHudMsSum += hudMs;
        ++m_HeartbeatFrameCosts;
    }
    inline void Fullscreen(const bool _bState) { m_bFullscreen = _bState; };
    inline bool Stopped() { return !m_bStarted; };

    inline DisplayOutput::spCDisplayOutput Display(uint32_t du = 0)
    {
        std::scoped_lock lockthis(m_displayListMutex);

        if (du >= m_displayUnits.size())
            return nullptr;

        return m_displayUnits[du]->spDisplay;
    }

    // Renderer of the overlay display: the one the startup screen and HUD
    // are drawn and created with.
    inline DisplayOutput::spCRenderer Renderer()
    {
        std::scoped_lock lockthis(m_displayListMutex);

        if (m_displayUnits.empty())
            return nullptr;
        const uint32_t du = m_OverlayDisplayUnit.load();
        return m_displayUnits[du < m_displayUnits.size() ? du : 0]->spRenderer;
    }

    // Display unit that draws the startup screen and HUD. Unit 0 unless the
    // platform moves it, as the Mac screensaver does when a display hotplug
    // leaves unit 0 on a view the system no longer shows.
    inline uint32_t OverlayDisplayUnit() const { return m_OverlayDisplayUnit.load(); }
    void SetOverlayDisplayUnit(uint32_t du);

    // Render thread only: the pointer is into a clip the render thread may destroy.
    const ContentDecoder::sClipMetadata* GetCurrentPlayingClipMetadata() const;
    // The playing dream's uuid and fps, copied under the lock: safe from other threads
    // (SendPing on the socket thread). Empty when nothing is playing.
    struct PlayingDream
    {
        std::string uuid;
        double fps = 0.0;
    };
    std::optional<PlayingDream> CopyCurrentPlayingDream() const;
    const ContentDecoder::sFrameMetadata* GetCurrentFrameMetadata() const;
    // The same metadata, copied: safe from other threads (SendPing on the socket thread).
    std::optional<ContentDecoder::sFrameMetadata> CopyCurrentFrameMetadata() const;
    double GetCurrentClipElapsedTime() const;

    void PlayNextDream(bool quickFade = false);
    void StartTransition();
    void UpdateTransition(double currentTime);
    bool IsTransitioning() const { return m_isTransitioning; }
    void SetTransitionDuration(float duration) { m_transitionDuration = duration; }
    bool IsJumpDisabled() const { 
        return m_pendingSeekCrossfade || 
               (m_isTransitioning && m_transitionDuration == 1.0f && !m_nextDreamDecision);
    }

    // Get the name of the current playlist
    std::string GetPlaylistName() const;
    
    // Get the PlaylistManager
    PlaylistManager& GetPlaylistManager() { return *m_playlistManager; }
    
    // Closes the clips and their files, for moving the content folder (#603); returns the
    // dream and frame that were playing. Not from the render thread.
    std::pair<std::string, int64_t> ReleaseClips();

    void PlayDreamNow(std::string_view _uuid, int64_t frameNumber,
                      std::string_view endReason = "play_dream");
    void EnqueuePlayDream(std::string uuid, int64_t frameNumber = -1);
    // Pass the playlist from PlaylistManager::preparePlaylist so the player thread
    // doesn't parse it again while frames are due (client#883).
    void EnqueuePlaylistChange(std::string uuid,
                               std::shared_ptr<const PreparedPlaylist> prepared = nullptr,
                               std::string endReason = "playlist");
    // Switches to the default playlist. Fetches and parses it on a background task,
    // so it is safe to call from the render thread (#916).
    void ResetPlaylist();
    
    // Set playlist from the start
    bool SetPlaylist(const std::string& playlistUUID, bool fetchPlaylist,
                     std::shared_ptr<const PreparedPlaylist> prepared = nullptr);

    // Set playlist at a given dream. Used to resume
    bool SetPlaylistAtDream(const std::string& playlistUUID, const std::string& dreamUUID, bool fetchPlaylist,
                            std::shared_ptr<const PreparedPlaylist> prepared = nullptr);
   
    void MarkForDeletion(std::string_view _uuid);
    // Drop a preloaded next clip for uuid if m_UpdateMutex can be taken without
    // blocking. No-op on the player thread, which may already hold the lock.
    void TryCancelPreloadForUuid(const std::string& uuid);
    // Retry deferred MP4 deletes for UUIDs that are no longer current/next.
    // Caller must hold m_UpdateMutex (Update, PlayNextDream, transitions).
    void FlushPendingVideoInvalidations();
    void SkipToNext(std::string_view endReason = "next");
    void ReturnToPrevious();
    void SkipForward(float _seconds);
    void RepeatClip();
    
    /// Sets up a clip for playing, that will start playing at startTimelineTime
    /// Returns true if the file was loaded successfully
    /*bool PlayClip(std::string_view _clipPath, double _startTimelineTime,
                  int64_t _seekFrame = -1, bool fastFade = false);*/
    //bool PlayClip(const Cache::Dream& dream, double _startTime, int64_t _seekFrame = -1, bool fastFade = false);
    bool PlayClip(const std::shared_ptr<const Cache::Dream>& dream, double _startTime, int64_t _seekFrame = -1, bool isTransition = false);
    // The clip's metadata; with an empty path, it fetches the streaming link on the decoder thread.
    ContentDecoder::sClipMetadata ClipMetadataFor(const std::shared_ptr<const Cache::Dream>& dream,
                                                  const std::string& path) const;
    
    void SetMultiDisplayMode(MultiDisplayMode mode)
    {
        m_MultiDisplayMode = mode;
    }
    uint32_t GetDisplayCount()
    {
        return static_cast<uint32_t>(m_displayUnits.size());
    }
    void ForceWidthAndHeight(uint32_t du, uint32_t _w, uint32_t _h);
    void SetVideoRotation(uint32_t du, uint32_t _degrees);

    void SetPaused(bool _bPaused, bool isUserInitiated = false) {
        bool stateChanged = (m_bPaused != _bPaused);
        m_bPaused = _bPaused;

        // User intent (remote/UI): drive m_UserPaused directly.
        // System/buffering may call SetPaused(true) while already user-paused; do not clear
        // m_UserPaused in that case or buffering-complete logic will wrongly auto-unpause.
        if (isUserInitiated) {
            m_UserPaused = _bPaused;
        } else if (!_bPaused) {
            m_UserPaused = false;
        }

        if (stateChanged) {
            g_Log->Info("Pause state changed to %s, syncing to server", _bPaused ? "paused" : "playing");
            EDreamClient::SendStateUpdate();
        }
    }

    // Keep track of preflight decision
    std::optional<PlaylistManager::NextDreamDecision> m_nextDreamDecision;

    // After a natural-transition preflight finds nothing cached, wait before
    // retrying instead of preflighting (and logging) on every frame.
    std::chrono::steady_clock::time_point m_nextTransitionPreflight{};
    // When the player started waiting at a transition for a preload in progress,
    // and which dream's (#1047).
    std::optional<std::chrono::steady_clock::time_point> m_preloadWaitStart;
    std::string m_preloadWaitUuid;
    static constexpr std::chrono::seconds kPreloadWithoutClipTimeout{120};
    void WaitForPreload();
    // When to next try skipping a dream that couldn't be opened (#903).
    std::chrono::steady_clock::time_point m_nextUnplayableSkip{};
    std::string m_unplayableLogged;  // last dream logged as having nothing to skip to
    
    // Length of a natural (not user-initiated) crossfade: the playlist's
    // transitionTime, or the default when unset, clamped to fit the clip.
    float NaturalFadeSeconds(const ContentDecoder::spCClip& clip = nullptr) const;
    // A crossfade stopped and left the current clip in place: undo its fade-out, so
    // it plays on to its own end (#1070).
    void CancelCurrentFadeOut();

    // Check if we need to prepare for transition
    bool shouldPrepareTransition(const ContentDecoder::spCClip& clip) const;
    
    // Prepare next clip for seamless/crossfade transition
    void prepareSeamlessTransition();
    void prepareCrossfadeTransition();

    bool PreloadClip(const std::shared_ptr<const Cache::Dream>& dream);

    // Sets a clip's decode rate from the current perceptual fps and its dream's activity level.
    void SyncClipRate(const ContentDecoder::spCClip& clip);

    // Handle buffering states
    void SetPausedForBuffering(bool paused) {
        m_PausedForBuffering = paused;
    }

    bool IsPausedForBuffering() const {
        return m_PausedForBuffering;
    }

    bool IsUserPaused() const {
        return m_UserPaused;
    }

    bool IsPaused() const {
        return m_bPaused;
    }

    bool IsAnyClipBuffering() const;
    bool IsPreloading() const;
    // The current clip has played to its end and is held on its last frame
    // because the next clip is not ready yet, or a crossfade is held because
    // the incoming clip ran out of frames partway through it.
    bool IsStalledAtTransition() const;

    // Ticks when a change of what's on screen settles: a new clip starts to
    // appear (its crossfade begins, a seamless swap, or a hard cut), or a
    // requested change is given up (nothing to play, fetch or decoder failed).
    // The client records it when a command asks for new content and shows the
    // buffering moon until it moves (client#474). Natural transitions tick it
    // too, which is harmless: they also mean new content is on screen.
    uint64_t GetContentSettledCount() const { return m_ContentSettledCount.load(); }
    // The clip waiting to fade in plays from a local file. Seeking into one
    // still takes up to a couple of seconds (decode from the keyframe), but
    // it isn't waiting on the network.
    bool IsIncomingClipLocal() const;
    // The clip on screen is playing below the requested speed because its
    // stream can't keep up (client#770). Shows the buffering moon.
    bool IsPlaybackSlowed() const;
    // The clip on screen started playing and then ran out of frames (stream or
    // disk too slow). Its initial fill, which may be a seek, isn't counted.
    bool IsCurrentClipRebuffering() const;
    // That clip's speed as a fraction of the requested one (1.0 = not slowed).
    double GetPlaybackSpeed() const;
    void NoteContentSettled() { m_ContentSettledCount.fetch_add(1); }
    bool IsAnyClipStreaming() const;
};

/*
        Helper for less typing...

*/
inline CPlayer& g_Player(void) { return (CPlayer::Instance()); }

#endif
