#import <OpenGL/OpenGL.h>

#import "ESScreensaverView.h"
#import "ESScreensaver.h"
#import <Bugsnag/Bugsnag.h>
#import <Sparkle/Sparkle.h>
#include <csignal>

#include "dlfcn.h"
#include "libgen.h"
#include "Log.h"
#include "DisplayOutput.h"
#include <atomic>

#ifndef SCREEN_SAVER
#import "Metal/SyphonOutput.h"
#endif

#ifdef SCREEN_SAVER
// All ScreenSaverView instances in legacyScreenSaver.appex share one gClient/g_Player.
// Refcount so Settings thumbnail stopAnimation cannot Deinit while Preview/fullscreen
// views are still running (that left a frozen last frame on screen).
static std::atomic<int> s_activeEngineViews{0};
#endif

@implementation ESScreensaverView
{
    BOOL m_bStarted;
    BOOL m_bPausedForSheet;  // YES when paused for Preferences sheet (no full shutdown)
    BOOL m_shouldRotate;     // YES when rotating the dream 90 deg for a portrait display
    int m_displayIdx;
    BOOL m_refreshRatePending;  // Screen or display not ready yet; retried each frame (#749)
    BOOL m_loggedNilScreen;     // Logged the window-has-no-screen diagnostic once
    NSSize m_initSize;          // Frame size the host gave initWithFrame (#235)
#ifdef SCREEN_SAVER
    BOOL m_graphicsContextAdded;  // AddGraphicsContext once per view (startAnimation may re-enter)
    BOOL m_forceExiting;          // Guard against re-entrant force-exit
#else
    // Syphon needs full-rate frames while the window is fully occluded. MTKView's
    // display link + nextDrawable drop to ~3Hz behind other apps, so we pause the
    // view and drive DoFrame ourselves, and hold an App Nap activity.
    dispatch_source_t m_occlusionFrameTimer;
    id<NSObject> m_syphonOcclusionActivity;
    BOOL m_observingOcclusion;
#endif
}

- (instancetype)initWithFrame:(NSRect)frame isPreview:(BOOL)isPreview
{
#ifdef SCREEN_SAVER
    //[Bugsnag start];
    self = [super initWithFrame:frame isPreview:isPreview];
#else
    //[SPUStandardUpdaterController init];
    
    self = [super initWithFrame:frame];
#endif
    //os_log(OS_LOG_DEFAULT, "EDTEST  INIT");


    m_updater = NULL;
    m_sparkleUpdater = NULL;
    m_sparkleUserDriver = nil;
    m_updateAvailable = NO;

    m_isFullScreen = !isPreview;
    m_isStopped = YES;
    m_bPausedForSheet = NO;
#ifndef SCREEN_SAVER
    s_appView = self;
    // Quit normally closes the window, which shuts the engine down (windowWillClose:), but
    // AppKit doesn't promise to close it, and exit() with the engine running crashes in
    // the static destructors (#918). Does nothing if the engine is already down.
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        [NSNotificationCenter.defaultCenter
            addObserverForName:NSApplicationWillTerminateNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*) {
                        [ESScreensaverView shutDownEngineBeforeExit];
                    }];
    });
#endif
    m_displayIdx = 0;
    m_refreshRatePending = NO;
    m_loggedNilScreen = NO;
    m_initSize = frame.size;
#ifdef SCREEN_SAVER
    m_graphicsContextAdded = NO;
    m_forceExiting = NO;
#endif

    m_isPreview = isPreview;
    DEBUG_LOG("INIT");

    // Initialize Sparkle updater for both app and screensaver
    // For screensaver: explicitly specify the bundle so Sparkle can find Info.plist
    // For app: full functionality with menu item connection
    
    NSLog(@"ESScreensaverView: Initializing Sparkle...");
    
#ifdef SCREEN_SAVER
    NSLog(@"ESScreensaverView: Running in SCREEN_SAVER mode (preview=%d)", (int)isPreview);
    // For screensaver: use explicit bundle initialization
    // This ensures Sparkle reads SUPublicEDKey and other settings from our bundle
    m_updater = nil;
    m_sparkleUpdater = nil;
    m_sparkleUserDriver = nil;

    // Settings thumbnail must not start Sparkle — it keeps legacyScreenSaver alive
    // after System Settings closes (and is useless in the preview host).
    if (!isPreview) {
    @try {
        NSBundle *screensaverBundle = [NSBundle bundleForClass:[self class]];
        NSLog(@"Sparkle: initializing for screensaver bundle: %@ at %@", 
              screensaverBundle.bundleIdentifier, screensaverBundle.bundlePath);
        
        SPUStandardUserDriver *userDriver = [[SPUStandardUserDriver alloc] initWithHostBundle:screensaverBundle delegate:self];
        m_sparkleUserDriver = userDriver;
        SPUUpdater *updater = [[SPUUpdater alloc] initWithHostBundle:screensaverBundle
                                                   applicationBundle:screensaverBundle
                                                          userDriver:userDriver
                                                            delegate:self];
        
        NSError *error = nil;
        if ([updater startUpdater:&error]) {
            m_sparkleUpdater = updater;
            m_sparkleUpdater.automaticallyChecksForUpdates = YES;
            // Hide "Skip this version" in update dialog (Sparkle 2.x allowsSkippingUpdates)
            if ([m_sparkleUpdater respondsToSelector:NSSelectorFromString(@"setAllowsSkippingUpdates:")]) {
                [m_sparkleUpdater setValue:@NO forKey:@"allowsSkippingUpdates"];
            }
            NSLog(@"Sparkle: successfully started for screensaver");
            
            // Trigger an immediate background check for updates
            [m_sparkleUpdater checkForUpdatesInBackground];
            NSLog(@"Sparkle: initiated background update check");
        } else {
            NSLog(@"Sparkle: failed to start - %@", error.localizedDescription);
        }
    } @catch (NSException *exception) {
        NSLog(@"Sparkle: exception during initialization - %@: %@", exception.name, exception.reason);
    }
    }
#else
    NSLog(@"ESScreensaverView: Running in APP mode");
    // For app: use standard controller
    m_sparkleUpdater = nil;
    // Isolated test runs (client#733) must not update themselves or prompt to.
    const BOOL startUpdater = getenv("INFINIDREAM_DATA_DIR") == NULL;
    m_updater = [[SPUStandardUpdaterController alloc] initWithStartingUpdater:startUpdater
                                                              updaterDelegate:self
                                                           userDriverDelegate:self];
    
    if (m_updater) {
        SPUUpdater *appUpdater = m_updater.updater;
        // Hide "Skip this version" in update dialog (Sparkle 2.x allowsSkippingUpdates)
        if ([appUpdater respondsToSelector:NSSelectorFromString(@"setAllowsSkippingUpdates:")]) {
            [appUpdater setValue:@NO forKey:@"allowsSkippingUpdates"];
        }
        if (startUpdater) {
            [appUpdater checkForUpdatesInBackground];
        }
    }
    
    // Connect "Check for Updates..." menu item to the updater (app only)
    [self connectCheckForUpdatesMenuItem];
#endif

    if (self)
    {
        [self _setVideoRectForSize:frame.size];
        {
            // Make sure we autoresize
            [self setAutoresizesSubviews:YES];
            view = NULL;
#ifdef SCREEN_SAVER
            [self setAnimationTimeInterval:-1];
#endif
        }
        
        
    }
    // Finally return our newly-initialized self
    return self;
}

// Set theRect (the Metal view's frame inside this view) and m_shouldRotate for
// a view of the given size.
- (void)_setVideoRectForSize:(NSSize)size
{
    NSRect newFrame = NSMakeRect(0, 0, size.width, size.height);

    // "Rotate on portrait displays": when enabled and the screen is taller
    // than it is wide, the dream is turned 90 deg (handled in the shader).
    // The constrained box then targets 9:16 instead of 16:9.
    m_shouldRotate =
        ESScreensaver_GetBoolSetting("settings.player.rotate_portrait", false) &&
        (size.width < size.height);

    if (ESScreensaver_GetBoolSetting("settings.player.preserve_AR", true)) {
        float targetAR = m_shouldRotate ? (9.0f / 16.0f) : (16.0f / 9.0f);
        if (newFrame.size.width / newFrame.size.height > targetAR)
        {
            // Wider than the target box: constrain width, center horizontally.
            newFrame.size = CGSizeMake(newFrame.size.height * targetAR, newFrame.size.height);
            newFrame.origin.x = (size.width - newFrame.size.width) / 2;
        } else {
            // Taller than the target box: constrain height, center vertically.
            newFrame.size = CGSizeMake(newFrame.size.width, newFrame.size.width / targetAR);
            newFrame.origin.y = (size.height - newFrame.size.height) / 2;
        }
    }

    theRect = newFrame;
}

#ifdef SCREEN_SAVER
static BOOL ESSystemSettingsIsRunning(void)
{
    for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications) {
        NSString *bid = app.bundleIdentifier;
        if ([bid isEqualToString:@"com.apple.SystemSettings"] ||
            [bid isEqualToString:@"com.apple.systempreferences"] ||
            [bid isEqualToString:@"com.apple.Preferences"]) {
            return YES;
        }
    }
    return NO;
}

static BOOL ESIsSystemSettingsApp_(NSRunningApplication *app)
{
    NSString *bid = app.bundleIdentifier;
    return [bid isEqualToString:@"com.apple.SystemSettings"] ||
           [bid isEqualToString:@"com.apple.systempreferences"] ||
           [bid isEqualToString:@"com.apple.Preferences"];
}

// Orphan watchdog state (#690, #755). WallpaperAgent can relaunch the appex
// right after a dismiss and then fail to kill it; the relaunch gets
// startAnimation but never stopAnimation/willstop, and plays unseen forever.
//
// The sandboxed appex can't read its own windows from CGWindowListCopyWindowInfo
// (no layer, no on-screen flag), so the check uses what NSWindow reports. A
// window the host is showing sits at a wallpaper level far below 0. A window
// WallpaperAgent has dropped (the orphan, or a view left behind when a display
// is added or removed) sits at NSNormalWindowLevel. isVisible doesn't separate
// them: an orphan relaunched after a hotplug reports visible, like a left-behind
// view. The process is orphaned when none of its saver views is live.
static const NSTimeInterval kOrphanSeconds = 10.0;
static const NSTimeInterval kOrphanCheckSeconds = 2.0;
static NSHashTable<ESScreensaverView *> *s_watchedViews = nil;
static NSTimer *s_orphanTimer = nil;
static NSTimeInterval s_orphanFor = 0;
static NSString *s_lastWatchState = nil;

// A nil window is unknown, never orphaned (that false-positived under System
// Settings Preview before). Level decides, with System Settings open or not:
// the views Settings hosts sit at the wallpaper level like any other.
static BOOL ESWindowLooksHosted(NSWindow *win)
{
    return !win || win.level != NSNormalWindowLevel;
}
#endif

// Refresh rate of a screen in Hz (#749). The current mode's rate is exact
// (e.g. 29.97), but built-in panels can report 0 for it, so fall back to
// maximumFramesPerSecond (120 on ProMotion), then to 60.
static double ESScreenRefreshRate(NSScreen* screen)
{
    double hz = 0.0;
    NSNumber* screenNumber = screen.deviceDescription[@"NSScreenNumber"];
    if (screenNumber != nil)
    {
        CGDisplayModeRef mode =
            CGDisplayCopyDisplayMode((CGDirectDisplayID)screenNumber.unsignedIntValue);
        if (mode != NULL)
        {
            hz = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
        }
    }
    if (hz <= 0.0)
    {
        if (@available(macOS 12.0, *))
            hz = (double)screen.maximumFramesPerSecond;
    }
    return hz > 0.0 ? hz : 60.0;
}

static NSScreen* ESScreenOverlapping(NSRect frame)
{
    NSScreen* best = nil;
    CGFloat bestArea = 0.0;
    for (NSScreen* screen in NSScreen.screens)
    {
        const NSRect overlap = NSIntersectionRect(frame, screen.frame);
        const CGFloat area = overlap.size.width * overlap.size.height;
        if (area > bestArea)
        {
            bestArea = area;
            best = screen;
        }
    }
    return best;
}

// The screen a window is on. A screensaver window on a secondary screen can have
// a nil .screen (seen at startup and after hotplug), with its frame given as that
// screen's rect in top-left (CoreGraphics) coordinates rather than Cocoa's
// bottom-left ones, e.g. -831,-1692 for a screen at -831,956 above a
// 956-point-high main screen. So match the frame as given, then flipped about
// the main screen.
static NSScreen* ESScreenForWindow(NSWindow* window)
{
    if (window == nil)
        return nil;
    if (window.screen != nil)
        return window.screen;
    NSRect frame = window.frame;
    if (NSScreen* screen = ESScreenOverlapping(frame))
        return screen;
    NSScreen* primary = NSScreen.screens.firstObject;
    if (primary == nil)
        return nil;
    frame.origin.y = NSMaxY(primary.frame) - NSMaxY(frame);
    return ESScreenOverlapping(frame);
}

// Pace the view to its screen's refresh rate, and give that rate to the display
// (CDisplayMetal::RefreshRateHz) for the player's late-tick threshold. Called
// again when the window moves to another screen or a screen's mode changes
// (hotplug). Until the window has a screen and the display exists, it stays
// pending and the draw loop retries.
- (void)_updateDisplayRefreshRate
{
    if (!m_bStarted || self.window == nil)
    {
        m_refreshRatePending = YES;
        return;
    }
    NSScreen* screen = ESScreenForWindow(self.window);
    if (self.window.screen == nil && !m_loggedNilScreen)
    {
        m_loggedNilScreen = YES;
        const NSRect f = self.window.frame;
        g_Log->Info("Display %d window has no screen; frame %.0f,%.0f %.0fx%.0f; using %s",
                    m_displayIdx, f.origin.x, f.origin.y, f.size.width, f.size.height,
                    screen ? screen.localizedName.UTF8String : "none");
        for (NSScreen* s in NSScreen.screens)
            g_Log->Info("  screen %s frame %.0f,%.0f %.0fx%.0f", s.localizedName.UTF8String,
                        s.frame.origin.x, s.frame.origin.y, s.frame.size.width, s.frame.size.height);
    }
    if (screen == nil)
    {
        m_refreshRatePending = YES;
        return;
    }
#ifdef SCREEN_SAVER
    // Draw at this screen's resolution (MTKView, in the app, tracks it itself).
    if (view != nil && view.screenScale != screen.backingScaleFactor)
    {
        view.screenScale = screen.backingScaleFactor;
        [self _logGeometry:"screen scale"];
    }
#endif
    const double hz = ESScreenRefreshRate(screen);
    const NSInteger fps = (NSInteger)lround(hz);
    if (view != nil && view.preferredFramesPerSecond != fps)
        view.preferredFramesPerSecond = fps;
    const int changed = ESScreensaver_SetRefreshRate(m_displayIdx, hz);
    m_refreshRatePending = (changed < 0);
    if (changed > 0)
        g_Log->Info("Display %d refresh rate %.2f Hz (%s)", m_displayIdx, hz,
                    screen.localizedName.UTF8String ?: "?");
}

// One line describing this view, its window, and the window's screen, for
// diagnosing per-display size mixups (#235).
- (void)_logGeometry:(const char*)where
{
    NSWindow* win = self.window;
    const NSRect vf = self.frame;
    if (win == nil)
    {
        g_Log->Info("Saver geometry (%s) display %d: init %.0fx%.0f, view %.0fx%.0f, no window",
                    where, m_displayIdx, m_initSize.width, m_initSize.height, vf.size.width,
                    vf.size.height);
        return;
    }
    const NSRect wf = win.frame;
    NSScreen* screen = ESScreenForWindow(win);
#ifdef SCREEN_SAVER
    // ESMetalView keeps its CAMetalLayer as the first sublayer.
    CALayer* sub = view.layer.sublayers.firstObject;
    const CGSize drawable = [sub isKindOfClass:[CAMetalLayer class]]
                                ? ((CAMetalLayer*)sub).drawableSize
                                : CGSizeZero;
#else
    const CGSize drawable = view ? view.drawableSize : CGSizeZero;
#endif
    g_Log->Info("Saver geometry (%s) display %d: init %.0fx%.0f, view %.0fx%.0f, metal %.0fx%.0f drawable "
                "%.0fx%.0f, window %.0f,%.0f %.0fx%.0f scale %.1f, screen %s%s %.0f,%.0f "
                "%.0fx%.0f scale %.1f",
                where, m_displayIdx, m_initSize.width, m_initSize.height, vf.size.width,
                vf.size.height, view.frame.size.width,
                view.frame.size.height, drawable.width, drawable.height, wf.origin.x,
                wf.origin.y, wf.size.width, wf.size.height, win.backingScaleFactor,
                screen ? screen.localizedName.UTF8String : "none",
                win.screen ? "" : " (guessed)", screen.frame.origin.x, screen.frame.origin.y,
                screen.frame.size.width, screen.frame.size.height, screen.backingScaleFactor);
}

#ifdef SCREEN_SAVER
// macOS bug (#235, also hit by Aerial): with two displays, legacyScreenSaver
// sometimes inits each display's view with the OTHER display's frame. The window
// is sized for its screen, but the view (and the Metal view and drawable sized
// from it) is not: the laptop shows a quarter of an external-sized image and the
// external screen has a laptop-sized image in one corner. Resize the view to its
// window when they disagree.
- (void)_matchWindowSize:(const char*)where
{
    NSWindow* win = self.window;
    if (m_isPreview || win == nil)
        return;
    const NSSize want = [win contentRectForFrameRect:win.frame].size;
    const NSSize have = self.frame.size;
    if (want.width < 1 || want.height < 1)
        return;
    if (fabs(want.width - have.width) < 1 && fabs(want.height - have.height) < 1)
        return;

    g_Log->Warning("Saver display %d (%s): view %.0fx%.0f doesn't match its window "
                   "%.0fx%.0f; resizing the view (#235)",
                   m_displayIdx, where, have.width, have.height, want.width, want.height);
    [self _logGeometry:"before resize"];

    [self setFrame:NSMakeRect(0, 0, want.width, want.height)];
    [self _setVideoRectForSize:want];
    if (view != nil)
    {
        view.frame = theRect;
        [view viewDidEndLiveResize];  // ESMetalView resizes its drawable here
        if (m_graphicsContextAdded)
            ESScreensaver_SetDisplaySize(m_displayIdx, (uint32_t)theRect.size.width,
                                         (uint32_t)theRect.size.height);
    }
    [self _logGeometry:"after resize"];
}

- (void)_windowDidResize:(NSNotification*)notification
{
    [self _matchWindowSize:"window resize"];
}
#endif

- (void)_screensChanged:(NSNotification*)notification
{
#ifdef SCREEN_SAVER
    [self _matchWindowSize:"screen change"];
#endif
    [self _updateDisplayRefreshRate];
}

- (void)viewDidMoveToWindow
{
    [super viewDidMoveToWindow];
    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    [nc removeObserver:self name:NSWindowDidChangeScreenNotification object:nil];
    [nc removeObserver:self name:NSApplicationDidChangeScreenParametersNotification object:nil];
#ifdef SCREEN_SAVER
    [nc removeObserver:self name:NSWindowDidResizeNotification object:nil];
#endif
    if (self.window != nil)
    {
        [nc addObserver:self
               selector:@selector(_screensChanged:)
                   name:NSWindowDidChangeScreenNotification
                 object:self.window];
        [nc addObserver:self
               selector:@selector(_screensChanged:)
                   name:NSApplicationDidChangeScreenParametersNotification
                 object:nil];
#ifdef SCREEN_SAVER
        [nc addObserver:self
               selector:@selector(_windowDidResize:)
                   name:NSWindowDidResizeNotification
                 object:self.window];
        // The log is already attached here (gClient's constructor does it when the
        // bundle loads), so a resize now is logged with its geometry.
        [self _matchWindowSize:"moved to window"];
#endif
        [self _updateDisplayRefreshRate];
    }
}

- (void)startAnimation
{
#ifdef SCREEN_SAVER
    // Opening Screensaver settings often spawns a second legacyScreenSaver process
    // (not the "(System Settings)" one). If another screensaver process holds the
    // instance lock, that ghost must not start a full engine — it survives Settings
    // close and makes hot-corner continue from the preview position.
    // If the app holds the lock this is a real screensaver: play offline (#756).
    ESScreensaver_ClaimInstance();
    // The data folder is another user's (#957): stay black; stderr has the reason.
    if (ESScreensaver_DataRootRefused())
        return;
    if (!m_isPreview && ESScreensaver_IsGhostInstance()) {
        g_Log->Info("Secondary non-preview screensaver instance — exiting (avoid Settings ghost)");
        [self _forceExitScreensaverWithReason:"secondary-instance" delaySeconds:0];
        return;
    }
#endif

#ifdef SCREEN_SAVER
    [self _matchWindowSize:"startAnimation"];
#endif

    //g_Log->Error("Test error 2");
    if (view == NULL)
    {
        // Without a Metal device we can't render: on a Mac whose GPU has no Metal
        // driver, MTLCopyAllDevices is empty and MTLCreateSystemDefaultDevice is
        // nil (#929). The saver logs it and stays black; the app says so and quits.
        id<MTLDevice> defaultDevice = MTLCreateSystemDefaultDevice();
        if (defaultDevice == nil)
        {
            g_Log->Error("No Metal device found: can't render");
#ifdef SCREEN_SAVER
            // Don't keep the lock while black: the app would show Busy (#934).
            ESScreensaver_ReleaseInstance();
            return;
#else
            NSAlert* alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleCritical;
            alert.messageText = @"No Metal-capable GPU was found";
            alert.informativeText = @"infinidream needs a Metal-capable graphics card to run.";
            [alert addButtonWithTitle:@"Quit"];
            [alert runModal];
            exit(EXIT_FAILURE);
#endif
        }
#ifdef SCREEN_SAVER
        ESMetalView* metalView =

            [[ESMetalView alloc] initWithFrame:theRect];
#else
        NSArray<id<MTLDevice>>* devices = MTLCopyAllDevices();
        id<MTLDevice> selectedDevice = nil;
        for (id<MTLDevice> device in devices)
        {
            if (!device.isLowPower)
            {
                selectedDevice = device;
                break; // Found the discrete GPU, exit the loop
            }
        }
        if (selectedDevice == nil)
            selectedDevice = defaultDevice;

        MTKView* metalView =

            [[MTKView alloc] initWithFrame:theRect device:selectedDevice];
#endif
        metalView.delegate = self;
        metalView.preferredFramesPerSecond = 60;  // Until the screen's rate is detected

        view = metalView;
        [self _updateDisplayRefreshRate];

        if (view)
        {
            // We make it a subview of the screensaver view
            [self addSubview:view];
        }
    }
#ifdef SCREEN_SAVER
    // macOS may re-enter startAnimation; only register the Metal view once or we
    // pile up duplicate displays and stall shared playback.
    if (view != NULL && !m_graphicsContextAdded)
    {
        m_displayIdx = ESScreenSaver_AddGraphicsContext((__bridge void*)view);
        m_graphicsContextAdded = YES;
    }
#else
    if (view != NULL)
    {
        m_displayIdx = ESScreenSaver_AddGraphicsContext((__bridge void*)view);
    }
#endif

    uint32_t width = (uint32_t)theRect.size.width;
    uint32_t height = (uint32_t)theRect.size.height;

#ifdef SCREEN_SAVER
    m_isHidden = NO;
#endif

    if (!m_bStarted)
    {

        if (!ESScreensaver_Start(m_isPreview, width, height))
            return;

        // Apply portrait rotation now that the renderer exists.
        ESScreensaver_SetVideoRotation(m_shouldRotate ? 90 : 0);

#ifdef SCREEN_SAVER
        g_Log->Info("Saver startAnimation on %f %f (preview=%d)",
                    self.frame.size.width, self.frame.size.height, (int)m_isPreview);
        if (!m_isPreview)
            [self _logGeometry:"startAnimation"];
#endif
       
        [self _beginThread];
        m_bStarted = YES;
        [self _updateDisplayRefreshRate];
#ifdef SCREEN_SAVER
        s_activeEngineViews.fetch_add(1);
        [self _startScreenConnectionMonitor];
#endif
    }

#ifndef SCREEN_SAVER
    [self _startOcclusionObserving];
    [self _updateOcclusionDrivenRendering];
#endif
    
#ifdef SCREEN_SAVER
    [super startAnimation];
#endif
}

- (void)stopAnimation
{
#ifdef SCREEN_SAVER
    [self _stopScreenConnectionMonitor];
    // This view stops drawing. Hand the overlay to another shown view, or back
    // to display 0 (the Settings thumbnail, when a full-screen Preview ends).
    if (m_bStarted && m_displayIdx != 0 && ESScreensaver_OverlayDisplay() == m_displayIdx) {
        [ESScreensaverView _updateOverlayDisplay];
        if (ESScreensaver_OverlayDisplay() == m_displayIdx)
            ESScreensaver_SetOverlayDisplay(0);
    }
    [NSCursor unhide];
    [self _stopRedrawTimer];
#else
    [self _stopOcclusionDrivenRendering];
    [self _stopOcclusionObserving];
    // Unregister from the Syphon directory before tearing down Metal/engine.
    SyphonOutput_Stop();
#endif
    // Paused for the settings sheet, the player is stopped but the engine is still
    // running, and needs the same shutdown (#918).
    BOOL wasPausedForSheet = m_bPausedForSheet;
    m_bPausedForSheet = NO;
    if (m_bStarted || wasPausedForSheet)
    {
        [self _endThread];
        m_bStarted = NO;

#ifdef SCREEN_SAVER
        // Only tear down the shared engine when the last view stops. Settings
        // thumbnail stop must not Kill Preview / real-saver playback.
        int remaining = s_activeEngineViews.fetch_sub(1) - 1;
        if (remaining < 0) {
            s_activeEngineViews.store(0);
            remaining = 0;
        }
        if (remaining == 0) {
            BOOL wasPreview = m_isPreview;
            [self _tearDownKeepAlives];
            ESScreensaver_Stop();
            ESScreensaver_Deinit();
            // Settings "(System Settings)" host often leaves the appex alive unless
            // we exit. Real fullscreen dismiss uses willstop → exit already.
            if (wasPreview) {
                g_Log->Info("Preview stopAnimation complete — exiting process");
                g_Log->Shutdown();
                exit(0);
            }
        } else {
            g_Log->Info("Saver stopAnimation: %d view(s) still active, keeping engine",
                        remaining);
        }
#else
        ESScreensaver_Stop();
        ESScreensaver_Deinit();
#endif
    }

#ifdef SCREEN_SAVER
    if (m_isHidden)
        [NSCursor unhide];
    m_isHidden = NO;
    [super stopAnimation];
#endif
}

- (void)pauseAnimationForSheet
{
#ifdef SCREEN_SAVER
    [self _stopScreenConnectionMonitor];
#else
    [self _stopOcclusionDrivenRendering];
#endif
    if (!m_bStarted || m_bPausedForSheet)
        return;
    [self _endThread];
    ESScreensaver_Stop();
    m_bPausedForSheet = YES;
    m_bStarted = NO;
}

- (BOOL)resumeAnimationFromSheet
{
    if (!m_bPausedForSheet)
        return NO;
    ESScreensaver_Resume();
    [self _beginThread];
    m_bStarted = YES;
    m_bPausedForSheet = NO;
#ifdef SCREEN_SAVER
    [self _startScreenConnectionMonitor];
    [super startAnimation];
#else
    [self _updateOcclusionDrivenRendering];
#endif
    return YES;  // Caller must NOT call startAnimation (would re-add display and retrigger full startup)
}

- (void)animateOneFrame
{
}

#ifdef SCREEN_SAVER
// Only async-signal-safe calls (code review M8). It used to log and call exit(0): a fault
// while the log's mutex was held deadlocked legacyScreenSaver, and exit ran the atexit
// handlers (ESLogExitTiming logs and sleeps) and static destructors under the engine's
// threads. _exit skips both, and still ends the saver quietly, as exit(0) did.
static void signal_handler(int)
{
    static const char kMessage[] = "infinidream screensaver: SIGSEGV, exiting\n";
    (void)write(STDERR_FILENO, kMessage, sizeof(kMessage) - 1);
    _exit(0);
}
#else
static __weak ESScreensaverView* s_appView = nil;

+ (void)shutDownEngineBeforeExit
{
    ESScreensaverView* view = s_appView;
    if (view != nil && (view->m_bStarted || view->m_bPausedForSheet))
        [view stopAnimation];
    // Without a started view, the engine itself.
    if (ESScreensaver_EngineRunning())
    {
        g_Log->Info("Shutting the engine down before exit");
        ESScreensaver_Stop();
        ESScreensaver_Deinit();
    }
}
#endif

- (void)_beginThread
{
    DEBUG_LOG("BEGINTHREAD");
    m_isStopped = NO;
#ifdef SCREEN_SAVER
    // Avoid duplicate observers if start/resume re-enters.
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
#endif
    [NSWorkspace.sharedWorkspace.notificationCenter
        addObserver:self
           selector:@selector(willStop:)
               name:NSWorkspaceWillSleepNotification
             object:nil];
    [NSDistributedNotificationCenter.defaultCenter
        addObserver:self
           selector:@selector(onSleepNote:)
               name:NSNotificationName(@"com.apple.screensaver.willstop")
             object:nil];
    // didstop is more reliably delivered than willstop on some macOS versions.
    [NSDistributedNotificationCenter.defaultCenter
        addObserver:self
           selector:@selector(onSleepNote:)
               name:NSNotificationName(@"com.apple.screensaver.didstop")
             object:nil];
#ifdef SCREEN_SAVER
    // If System Settings spawned/warmed this non-preview process, it often never
    // gets stopAnimation when Settings closes — only the "(System Settings)"
    // process dies. Exit when System Settings quits so hot-corner gets a fresh start.
    if (!m_isPreview && ESSystemSettingsIsRunning()) {
        [NSWorkspace.sharedWorkspace.notificationCenter
            addObserver:self
               selector:@selector(onAppTerminated:)
                   name:NSWorkspaceDidTerminateApplicationNotification
                 object:nil];
        g_Log->Info("Watching System Settings terminate (warm non-preview instance)");
    }
#endif
#ifdef SCREEN_SAVER
    // Only in the saver. In the app this replaced Bugsnag's handler, and its exit(0) ran
    // static destructors under the engine's threads, so every segfault was reported as
    // "mutex lock failed" from the exit, not from the fault (#918).
    std::signal(SIGSEGV, signal_handler);
#endif
}

#ifdef SCREEN_SAVER
- (void)onAppTerminated:(NSNotification *)notif
{
    NSRunningApplication *app = notif.userInfo[NSWorkspaceApplicationKey];
    if (!app || !ESIsSystemSettingsApp_(app))
        return;
    // Real hot-corner / Preview fullscreen uses screensaver window level; leave those alone.
    NSWindow *win = self.window;
    if (win && win.level >= NSScreenSaverWindowLevel)
        return;
    g_Log->Info("System Settings terminated — exiting warm screensaver process");
    [self _forceExitScreensaverWithReason:"system-settings-quit" delaySeconds:0];
}
#endif

- (void)willStop:(NSNotification*)notification
{
#ifdef SCREEN_SAVER
    // NSWorkspaceWillSleepNotification — machine sleep, not screensaver dismiss.
    // Settings thumbnail must not exit the appex (would freeze Preview/fullscreen).
    if (m_isPreview)
        return;
    g_Log->Info("Killed by system from willStop (sleep)");
    if (@available(macOS 14.0, *)) {
        // Delay slightly so macOS can finish sleep transitions without relaunch churn.
        [self _forceExitScreensaverWithReason:"willStop/sleep" delaySeconds:2.0];
    }
#endif
}

- (void)onSleepNote:(NSNotification*)notif
{
#ifdef SCREEN_SAVER
    // Preview thumbnail shares this process; ignore dismiss notes so we don't
    // exit(0) while a full-screen Preview/saver view is still alive.
    if (m_isPreview)
        return;
    g_Log->Info("Killed by system from onSleepNote %s", notif.name.UTF8String);
    if (@available(macOS 14.0, *)) {
        // Engine is torn down immediately; only the exit is delayed. Exiting
        // instantly races WallpaperAgent: loginwindow releases its wallpaper
        // assertions ~300ms apart, and if we die between them WallpaperAgent
        // treats it as a crash and relaunches the extension, then fails to kill
        // the relaunch ("Could not signal service ... Operation not permitted"),
        // leaving an orphan that gets startAnimation and plays forever (#690).
        // In practice legacyScreenSaver calls exit() itself ~200ms after
        // willstop, before this timer; ESLogExitTiming holds that exit instead.
        [self _forceExitScreensaverWithReason:notif.name.UTF8String delaySeconds:2.0];
    }
#endif
}

#pragma mark - Keep-alive teardown + dismiss fallback

// legacyScreenSaver.appex often neither calls stopAnimation nor posts willstop
// (FB13041503). Without an explicit exit(0), Metal's redraw timer and Sparkle
// keep the appex process alive after the user dismisses the saver.

- (void)_stopRedrawTimer
{
#ifdef SCREEN_SAVER
#ifdef USE_METAL
    if ([view respondsToSelector:@selector(stopRedrawTimer)]) {
        [view stopRedrawTimer];
    }
#endif
#endif
}

- (void)_tearDownKeepAlives
{
#ifdef SCREEN_SAVER
    [self _stopRedrawTimer];
    if (m_sparkleUpdater) {
        m_sparkleUpdater.automaticallyChecksForUpdates = NO;
        m_sparkleUpdater = nil;
    }
    m_sparkleUserDriver = nil;
#endif
}

#ifdef SCREEN_SAVER
// Exit-timing diagnostics (#690): who ends the process after a force-exit
// request — our delayed exit(0), some other exit() (e.g. the extension runtime
// after WallpaperAgent drops us), or neither line logged => killed by signal.
static CFAbsoluteTime s_exitRequestedAt = 0;
static bool s_exitRequested = false;
static std::atomic<bool> s_logShutDown{false};

static void ESShutdownLogOnce(void)
{
    if (!s_logShutDown.exchange(true))
        g_Log->Shutdown();
}

// legacyScreenSaver's own code calls exit() ~200ms after loginwindow stops the
// saver. WallpaperAgent decides to remove the saver only when loginwindow
// releases its second assertion, 300-370ms after the first (observed on
// macOS 26.6). If the process dies before that, WallpaperAgent treats it as a
// crash and relaunches an orphan (#690). Nothing in-process signals the remove,
// so hold the dying process until a fixed point after willstop. Heuristic; the
// orphan watchdog is the backstop if Apple's timing drifts past this.
static const NSTimeInterval kExitHoldAfterWillStopSeconds = 1.0;

static void ESLogExitTiming(void)
{
    if (s_logShutDown.load() || !s_exitRequested)
        return;
    NSTimeInterval elapsed = CFAbsoluteTimeGetCurrent() - s_exitRequestedAt;
    g_Log->Info("Process exit() %.0f ms after force-exit request (not our delayed exit)",
                elapsed * 1000.0);
    if (elapsed < kExitHoldAfterWillStopSeconds) {
        NSTimeInterval hold = kExitHoldAfterWillStopSeconds - elapsed;
        g_Log->Info("Holding exit %.0f ms so WallpaperAgent removes the saver first", hold * 1000.0);
        usleep((useconds_t)(hold * 1e6));
    }
    ESShutdownLogOnce();
}
#endif

- (void)_forceExitScreensaverWithReason:(const char *)reason delaySeconds:(NSTimeInterval)delaySeconds
{
#ifdef SCREEN_SAVER
    if (m_forceExiting)
        return;
    m_forceExiting = YES;
    if (!s_exitRequested) {
        s_exitRequested = true;
        s_exitRequestedAt = CFAbsoluteTimeGetCurrent();
        atexit(ESLogExitTiming);
    }

    [self _stopScreenConnectionMonitor];
    [self _tearDownKeepAlives];
    m_isStopped = YES;

    g_Log->Info("Screensaver force-exit (%s)", reason ? reason : "unknown");
    // Process is dying — shut down the shared engine regardless of other views.
    if (m_bStarted) {
        s_activeEngineViews.store(0);
        ESScreensaver_Stop();
        ESScreensaver_Deinit();
        m_bStarted = NO;
    } else if (s_activeEngineViews.load() > 0) {
        s_activeEngineViews.store(0);
        ESScreensaver_Stop();
        ESScreensaver_Deinit();
    }

    if (delaySeconds <= 0) {
        ESShutdownLogOnce();
        exit(0);
    }
    // Keep the log open during the delay so ESLogExitTiming can record an
    // earlier exit by someone else.
    g_Log->Info("Engine stopped; exit(0) scheduled in %.1fs", delaySeconds);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delaySeconds * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                       g_Log->Info("Delayed exit(0) firing %.0f ms after force-exit request",
                                   (CFAbsoluteTimeGetCurrent() - s_exitRequestedAt) * 1000.0);
                       ESShutdownLogOnce();
                       exit(0);
                   });
#endif
}

- (void)_startScreenConnectionMonitor
{
#ifdef SCREEN_SAVER
    if (m_isPreview)
        return;
    if (!s_watchedViews)
        s_watchedViews = [NSHashTable weakObjectsHashTable];
    [s_watchedViews addObject:self];
    if (s_orphanTimer)
        return;
    s_orphanFor = 0;
    s_orphanTimer = [NSTimer scheduledTimerWithTimeInterval:kOrphanCheckSeconds
                                                    repeats:YES
                                                      block:^(NSTimer *t) {
        [ESScreensaverView _checkForOrphanedProcess:t.timeInterval];
    }];
#endif
}

#ifdef SCREEN_SAVER
+ (void)_checkForOrphanedProcess:(NSTimeInterval)interval
{
    NSArray<ESScreensaverView *> *views = s_watchedViews.allObjects;
    if (views.count == 0) {
        s_orphanFor = 0;
        return;
    }
    NSUInteger live = 0;
    NSMutableString *state = [NSMutableString string];
    for (ESScreensaverView *v in views) {
        NSWindow *w = v.window;
        if (ESWindowLooksHosted(w))
            live++;
        // occluded is logged as evidence only, in case level stops being enough.
        [state appendFormat:@" [%ld level=%ld visible=%d occluded=%d]",
                            (long)(w ? w.windowNumber : -1), (long)w.level, (int)w.isVisible,
                            (int)!(w.occlusionState & NSWindowOcclusionStateVisible)];
    }
    // Logged as evidence only, like occluded.
    if (ESSystemSettingsIsRunning())
        [state appendString:@" settings=1"];
    [ESScreensaverView _updateOverlayDisplay];
    // Log only on change: a hotplug or an orphan shows up as one line.
    NSString *summary = [NSString stringWithFormat:@"%lu of %lu view(s) live:%@",
                                                   (unsigned long)live,
                                                   (unsigned long)views.count, state];
    if (![summary isEqualToString:s_lastWatchState]) {
        s_lastWatchState = summary;
        g_Log->Info("Saver watchdog: %s", summary.UTF8String);
    }
    if (live > 0) {
        s_orphanFor = 0;
        return;
    }
    s_orphanFor += interval;
    if (s_orphanFor >= kOrphanSeconds) {
        g_Log->Info("No saver view shown by the host for %.0fs; exiting orphaned process",
                    s_orphanFor);
        [views.firstObject _forceExitScreensaverWithReason:"orphan-not-hosted" delaySeconds:0];
    }
}
#endif

#ifdef SCREEN_SAVER
// The engine draws the startup screen and HUD on one display. A hotplug can
// leave that display on a view the host has dropped, with the overlay drawn
// where nobody sees it, so keep it on a view the host is showing.
+ (void)_updateOverlayDisplay
{
    const int current = ESScreensaver_OverlayDisplay();
    int best = -1;
    for (ESScreensaverView *v in s_watchedViews.allObjects) {
        NSWindow *w = v.window;
        if (!w || w.level == NSNormalWindowLevel)
            continue;
        if (v->m_displayIdx == current)
            return;
        if (best < 0 || v->m_displayIdx < best)
            best = v->m_displayIdx;
    }
    if (best < 0)
        return;
    g_Log->Info("Overlay moves from display %d to %d", current, best);
    ESScreensaver_SetOverlayDisplay(best);
}
#endif

- (void)_stopScreenConnectionMonitor
{
#ifdef SCREEN_SAVER
    [s_watchedViews removeObject:self];
    if (s_watchedViews.count == 0 && s_orphanTimer) {
        [s_orphanTimer invalidate];
        s_orphanTimer = nil;
        s_orphanFor = 0;
    }
#endif
}

- (void)_endThread
{
    m_isStopped = YES;
#ifdef SCREEN_SAVER
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
#endif
}

- (void)windowDidResize
{
    NSRect videoFrame = self.frame;

    // "Rotate on portrait displays": when enabled and the display is taller
    // than it is wide (aspect < 1), the dream is turned 90 degrees so the
    // landscape content fits a portrait screen. The shader does the actual
    // rotation; here we just pick the target box aspect (9:16 when rotated).
    BOOL shouldRotate =
        ESScreensaver_GetBoolSetting("settings.player.rotate_portrait", false) &&
        (self.frame.size.width < self.frame.size.height);

    // Set background to black for letterboxing/pillarboxing
    if (self.window) {
        self.window.backgroundColor = [NSColor blackColor];
    }

    // Only apply aspect ratio constraint if the setting is enabled
    if (ESScreensaver_GetBoolSetting("settings.player.preserve_AR", true)) {
        float frameAR = self.frame.size.width / self.frame.size.height;
        // Rotated content is 9:16; otherwise the dream is 16:9.
        float targetAR = shouldRotate ? (9.0f / 16.0f) : (16.0f / 9.0f);

        // Only adjust if aspect ratio differs significantly from the target
        if (fabsf(frameAR - targetAR) > 0.01f)
        {
            NSSize constrainedSize = self.frame.size;

            if (frameAR > targetAR)  // Frame is wider than the target box
            {
                // Constrain width and center horizontally
                constrainedSize.width = constrainedSize.height * targetAR;
                CGFloat xOffset = (self.frame.size.width - constrainedSize.width) / 2.0f;
                videoFrame = NSMakeRect(xOffset, 0, constrainedSize.width, constrainedSize.height);
            }
            else  // Frame is taller than the target box
            {
                // Constrain height and center vertically
                constrainedSize.height = constrainedSize.width / targetAR;
                CGFloat yOffset = (self.frame.size.height - constrainedSize.height) / 2.0f;
                videoFrame = NSMakeRect(0, yOffset, constrainedSize.width, constrainedSize.height);
            }
        }
    } else {
        // When preserve AR is disabled, fill the entire window
        videoFrame = self.frame;
    }

    view.frame = videoFrame;

    ESScreensaver_SetVideoRotation(shouldRotate ? 90 : 0);
    ESScreensaver_ForceWidthAndHeight((uint32_t)videoFrame.size.width,
                                      (uint32_t)videoFrame.size.height);
}

- (BOOL)hasConfigureSheet
{
#ifdef SCREEN_SAVER
    return NO;  // Hide Options button in System Settings when running as screensaver
#else
    return YES; // App can open settings dialog
#endif
}

- (NSWindow*)configureSheet
{
    if (!m_config)
    {
        m_config =
            [[ESConfiguration alloc] initWithWindowNibName:@"SettingsDialog"];
    }
    else if (m_config.isWindowLoaded)
    {
        // Show the saved settings, not what was left in the fields after Cancel.
        [m_config loadSettings];
    }

    return m_config.window;
}

- (void)flagsChanged:(NSEvent*)ev
{
    if (ev.keyCode == 63) // FN Key
        return;

    [super flagsChanged:ev];
}

- (void)keyDown:(NSEvent*)ev
{
    BOOL handled = NO;

    NSString* characters = ev.charactersIgnoringModifiers;
    //NSLog(@"char: %@ - %@", ev.charactersIgnoringModifiers, ev.characters);
    unsigned int characterIndex,
        characterCount = (unsigned int)characters.length;

    for (characterIndex = 0; characterIndex < characterCount; characterIndex++)
    {
        unichar c = [characters characterAtIndex:characterIndex];
        // Convert to lowercase to support both 'c' and 'C' (shift+c)
        if (c >= 'A' && c <= 'Z')
            c = c + ('a' - 'A');
        using namespace DisplayOutput;

        std::map<unichar, CKeyEvent::eKeyCode> keyMap = {
            {NSRightArrowFunctionKey, CKeyEvent::eKeyCode::KEY_RIGHT},
            {NSLeftArrowFunctionKey, CKeyEvent::eKeyCode::KEY_LEFT},
            {NSUpArrowFunctionKey, CKeyEvent::eKeyCode::KEY_UP},
            {NSDownArrowFunctionKey, CKeyEvent::eKeyCode::KEY_DOWN},
            {NSF1FunctionKey, CKeyEvent::eKeyCode::KEY_F1},
            {NSF2FunctionKey, CKeyEvent::eKeyCode::KEY_F2},
            //            {NSF3FunctionKey, CKeyEvent::eKeyCode::KEY_F3},
            //            {NSF4FunctionKey, CKeyEvent::eKeyCode::KEY_F4},
            //            {NSF5FunctionKey, CKeyEvent::eKeyCode::KEY_F5},
            //            {NSF6FunctionKey, CKeyEvent::eKeyCode::KEY_F6},
            //            {NSF7FunctionKey, CKeyEvent::eKeyCode::KEY_F7},
            //            {NSF8FunctionKey, CKeyEvent::eKeyCode::KEY_F8},
            //            {NSF9FunctionKey, CKeyEvent::eKeyCode::KEY_F9},
            //            {NSF10FunctionKey, CKeyEvent::eKeyCode::KEY_F10},
            //            {NSF11FunctionKey, CKeyEvent::eKeyCode::KEY_F11},
            //            {NSF12FunctionKey, CKeyEvent::eKeyCode::KEY_F12},
            //            {NSDeleteFunctionKey, CKeyEvent::eKeyCode::KEY_DELETE},
            //            {NSHomeFunctionKey, CKeyEvent::eKeyCode::KEY_HOME},
            //            {NSEndFunctionKey, CKeyEvent::eKeyCode::KEY_END},
            //            {NSPageUpFunctionKey, CKeyEvent::eKeyCode::KEY_PAGEUP},
            //            {NSPageDownFunctionKey, CKeyEvent::eKeyCode::KEY_PAGEDOWN},
            {'0', CKeyEvent::eKeyCode::KEY_0},
            {'1', CKeyEvent::eKeyCode::KEY_1},
            {'2', CKeyEvent::eKeyCode::KEY_2},
            {'3', CKeyEvent::eKeyCode::KEY_3},
            {'4', CKeyEvent::eKeyCode::KEY_4},
            {'5', CKeyEvent::eKeyCode::KEY_5},
            {'6', CKeyEvent::eKeyCode::KEY_6},
            {'7', CKeyEvent::eKeyCode::KEY_7},
            {'8', CKeyEvent::eKeyCode::KEY_8},
            {'9', CKeyEvent::eKeyCode::KEY_9},
            //{'\b', CKeyEvent::eKeyCode::KEY_BACKSPACE},
            //{'\r', CKeyEvent::eKeyCode::KEY_ENTER},
            //{'\t', CKeyEvent::eKeyCode::KEY_TAB},
            //{' ', CKeyEvent::eKeyCode::KEY_SPACE},
            {'a', CKeyEvent::eKeyCode::KEY_A},
            {'b', CKeyEvent::eKeyCode::KEY_B},
            {'c', CKeyEvent::eKeyCode::KEY_C},
            {'d', CKeyEvent::eKeyCode::KEY_D},
            //            {'e', CKeyEvent::eKeyCode::KEY_E},
            //            {'f', CKeyEvent::eKeyCode::KEY_F},
            //            {'g', CKeyEvent::eKeyCode::KEY_G},
            {'h', CKeyEvent::eKeyCode::KEY_H},
            //            {'i', CKeyEvent::eKeyCode::KEY_I},
            {'j', CKeyEvent::eKeyCode::KEY_J},
            {'k', CKeyEvent::eKeyCode::KEY_K},
            {'l', CKeyEvent::eKeyCode::KEY_L},
            //            {'m', CKeyEvent::eKeyCode::KEY_M},
            {'n', CKeyEvent::eKeyCode::KEY_N},
            //            {'o', CKeyEvent::eKeyCode::KEY_O},
            //            {'p', CKeyEvent::eKeyCode::KEY_P},
            //            {'q', CKeyEvent::eKeyCode::KEY_Q},
            {'r', CKeyEvent::eKeyCode::KEY_R},
            {'s', CKeyEvent::eKeyCode::KEY_S},
            //            {'t', CKeyEvent::eKeyCode::KEY_T},
            //            {'u', CKeyEvent::eKeyCode::KEY_U},
            {'v', CKeyEvent::eKeyCode::KEY_V},
            {'w', CKeyEvent::eKeyCode::KEY_W},
            //            {'x', CKeyEvent::eKeyCode::KEY_X},
            //            {'y', CKeyEvent::eKeyCode::KEY_Y},
            //            {'z', CKeyEvent::eKeyCode::KEY_Z}
        };
        // Assuming 'keyCode' is the key code received
        auto it = keyMap.find(c);
        if (it != keyMap.end())
        {
            ESScreensaver_AppendKeyEvent(it->second);
            handled = YES;
        }
    }
    // If we didn't handle the key press, send it to the parent class
    if (handled == NO)
        [super keyDown:ev];
}

// Called immediately before relaunching.
- (void)updaterWillRelaunchApplication:(SPUUpdater*)__unused updater
{
    // Close any open configuration sheet
    if (m_config != NULL)
        [NSApp endSheet:m_config.window];
    
    // Stop animation and cleanup before relaunch
    [self stopAnimation];
}

// Called when Sparkle finds a valid update
- (void)updater:(SPUUpdater *)updater didFindValidUpdate:(SUAppcastItem *)item
{
    m_updateAvailable = YES;
    ESScreensaver_SetUpdateAvailable(true);
    NSLog(@"Sparkle found valid update: %@", item.displayVersionString);
}

// Called when Sparkle does not find an update
- (void)updaterDidNotFindUpdate:(SPUUpdater *)updater
{
    m_updateAvailable = NO;
    ESScreensaver_SetUpdateAvailable(false);
    NSLog(@"Sparkle did not find an update");
}

// Provide the appcast URL for Sparkle (required for screensaver bundle)
- (nullable NSString *)feedURLStringForUpdater:(SPUUpdater *)updater
{
    // First try to get URL from bundle's Info.plist
    NSBundle *bundle = [NSBundle bundleForClass:[self class]];
    NSString *feedURL = [bundle objectForInfoDictionaryKey:@"SUFeedURL"];
    
    if (feedURL && feedURL.length > 0) {
        NSLog(@"Sparkle feed URL from bundle: %@", feedURL);
        return feedURL;
    }
    
    // Fallback to hardcoded URL based on build configuration
#ifdef DEBUG
    feedURL = @"https://infinidream.ai/stage/appcast.xml";
#else
    feedURL = @"https://infinidream.ai/alpha/appcast.xml";
#endif
    
    NSLog(@"Sparkle feed URL (fallback): %@", feedURL);
    return feedURL;
}

// For screensaver: don't prompt user for permission, just check silently
- (BOOL)updaterShouldPromptForPermissionToCheckForUpdates:(SPUUpdater *)updater
{
#ifdef SCREEN_SAVER
    // Screensaver should never show permission dialogs
    return NO;
#else
    // App can show the standard permission dialog
    return YES;
#endif
}

#pragma mark - SPUStandardUserDriverDelegate (hide "Skip this version" button)

// Prevent Sparkle from showing modal update dialogs in screensaver
// Modal dialogs cause legacyScreenSaver.appex to crash/terminate
- (BOOL)standardUserDriverShouldHandleShowingScheduledUpdate:(SUAppcastItem *)update andInImmediateFocus:(BOOL)immediateFocus
{
#ifdef SCREEN_SAVER
    // Screensaver: Don't show modal update dialog - just track that update is available
    // The HUD indicator will show the update icon to the user
    NSLog(@"Sparkle: Update available but suppressing modal dialog in screensaver: %@", update.displayVersionString);
    return NO;  // Don't show the dialog
#else
    // App: Show the update dialog normally
    return YES;
#endif
}

static void hideSkipButtonInView(NSView *view)
{
    if (!view) return;
    if ([view isKindOfClass:[NSButton class]]) {
        NSButton *btn = (NSButton *)view;
        NSString *title = [btn title];
        if ([title rangeOfString:@"Skip" options:NSCaseInsensitiveSearch].location != NSNotFound) {
            [btn setHidden:YES];
        }
    }
    for (NSView *sub in [view subviews]) {
        hideSkipButtonInView(sub);
    }
}

- (void)standardUserDriverWillHandleShowingUpdate:(BOOL)handleShowingUpdate forUpdate:(SUAppcastItem *)update state:(SPUUserUpdateState *)state
{
#ifdef SCREEN_SAVER
    // Screensaver: We suppress the modal dialog, so this should not be called
    // But if it is, do nothing to avoid any modal UI
    NSLog(@"Sparkle: standardUserDriverWillHandleShowingUpdate called in screensaver (should be suppressed)");
    return;
#else
    // App: Hide the "Skip this version" button in the update dialog
    id userDriver = m_updater ? m_updater.userDriver : nil;
    if (!userDriver) return;

    __weak id weakDriver = userDriver;
    // Run after the update alert window is built and shown
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        id driver = weakDriver;
        if (!driver) return;
        NSWindowController *alert = [driver valueForKey:@"activeUpdateAlert"];
        if (!alert || ![alert isKindOfClass:[NSWindowController class]]) return;
        NSWindow *window = [alert window];
        if (!window) return;
        NSView *contentView = [window contentView];
        hideSkipButtonInView(contentView);
    });
#endif
}

// Check if an update is available
- (BOOL)isUpdateAvailable
{
    return m_updateAvailable;
}

#ifndef SCREEN_SAVER
- (void)checkForUpdates:(id)sender
{
    if (m_updater != nil) {
        [m_updater checkForUpdates:sender];
    }
}

- (SPUStandardUpdaterController*)updaterController
{
    return m_updater;
}

- (void)connectCheckForUpdatesMenuItem
{
    // Find the "Check for Updates..." menu item and connect it to the updater
    NSMenu *mainMenu = [NSApp mainMenu];
    if (!mainMenu) return;
    
    // Search through all menu items
    for (NSMenuItem *topItem in mainMenu.itemArray) {
        NSMenu *submenu = topItem.submenu;
        if (!submenu) continue;
        
        for (NSMenuItem *item in submenu.itemArray) {
            if ([item.title isEqualToString:@"Check for Updates..."] ||
                [item.title hasPrefix:@"Check for Updates"]) {
                // Connect to our updater controller
                item.target = m_updater;
                item.action = @selector(checkForUpdates:);
                NSLog(@"Connected 'Check for Updates' menu item to Sparkle updater");
                return;
            }
        }
    }
    NSLog(@"Warning: Could not find 'Check for Updates' menu item");
}
#endif


- (BOOL)fullscreen
{
    return m_isFullScreen;
}

- (void)setFullScreen:(BOOL)fullscreen
{
    m_isFullScreen = fullscreen;
}

- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size
{
}
#ifdef SCREEN_SAVER
- (void)drawInMetalView:(ESMetalView*)view
#else
- (void)drawInMTKView:(MTKView*)view
#endif
{
    DEBUG_LOG("DRAW_IN_METAL_VIEW");
#ifndef SCREEN_SAVER
    // Pick up Syphon toggle while already occluded (no occlusion notification).
    [self _updateOcclusionDrivenRendering];
#endif
    if (!m_isStopped)
    {
        @autoreleasepool
        {
            ESScreensaver_DoFrame(m_displayIdx);
            if (m_refreshRatePending)
                [self _updateDisplayRefreshRate];
#ifdef SCREEN_SAVER
            if (!m_isPreview && CGCursorIsVisible())
            {
                [NSCursor hide];
                m_isHidden = YES;
            }
#endif
        }
    }
}

#ifndef SCREEN_SAVER
- (void)_startOcclusionObserving
{
    if (m_observingOcclusion)
        return;
    m_observingOcclusion = YES;
    [[NSNotificationCenter defaultCenter]
        addObserver:self
           selector:@selector(_windowOcclusionStateDidChange:)
               name:NSWindowDidChangeOcclusionStateNotification
             object:nil];
}

- (void)_stopOcclusionObserving
{
    if (!m_observingOcclusion)
        return;
    m_observingOcclusion = NO;
    [[NSNotificationCenter defaultCenter] removeObserver:self
                                                     name:NSWindowDidChangeOcclusionStateNotification
                                                   object:nil];
}

- (void)_windowOcclusionStateDidChange:(NSNotification*)notification
{
    NSWindow* window = self.window;
    if (!window || notification.object != window)
        return;
    [self _updateOcclusionDrivenRendering];
}

- (BOOL)_needsOcclusionDrivenRendering
{
    if (m_isStopped || !m_bStarted || !view)
        return NO;
    // Full-rate occluded clock is only for live Syphon receivers; otherwise
    // let MTKView's display link drop while covered. (No server runs while
    // the setting is off, so this also covers the setting.)
    if (!SyphonOutput_HasClients())
        return NO;
    NSWindow* window = self.window;
    if (!window)
        return YES;
    return (window.occlusionState & NSWindowOcclusionStateVisible) == 0;
}

- (void)_updateOcclusionDrivenRendering
{
    if ([self _needsOcclusionDrivenRendering])
        [self _startOcclusionDrivenRendering];
    else
        [self _stopOcclusionDrivenRendering];
}

- (void)_startOcclusionDrivenRendering
{
    if (m_occlusionFrameTimer)
        return;

    // Stop MTKView's display link so we don't race nextDrawable while occluded.
    view.paused = YES;

    if (!m_syphonOcclusionActivity)
    {
        m_syphonOcclusionActivity = [[NSProcessInfo processInfo]
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                              reason:@"Syphon output while window occluded"];
    }

    __weak ESScreensaverView* weakSelf = self;
    dispatch_source_t timer =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                               dispatch_get_main_queue());
    // Zero leeway — App Nap still coalesces NSTimers. Tick at the detected
    // display rate (#749) so the player's late-tick threshold still holds.
    const NSInteger fps = view.preferredFramesPerSecond > 0 ? view.preferredFramesPerSecond : 60;
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / fps, 0);
    dispatch_source_set_event_handler(timer, ^{
        ESScreensaverView* strongSelf = weakSelf;
        if (!strongSelf)
            return;
        [strongSelf _occlusionDrivenFrame];
    });
    m_occlusionFrameTimer = timer;
    dispatch_resume(timer);
    g_Log->Info("Syphon occlusion clock started (offscreen Metal path)");
}

- (void)_stopOcclusionDrivenRendering
{
    if (m_occlusionFrameTimer)
    {
        dispatch_source_cancel(m_occlusionFrameTimer);
        m_occlusionFrameTimer = nil;
        g_Log->Info("Syphon occlusion clock stopped");
    }
    if (m_syphonOcclusionActivity)
    {
        [[NSProcessInfo processInfo] endActivity:m_syphonOcclusionActivity];
        m_syphonOcclusionActivity = nil;
    }
    if (view)
        view.paused = NO;
}

- (void)_occlusionDrivenFrame
{
    if (![self _needsOcclusionDrivenRendering])
    {
        [self _stopOcclusionDrivenRendering];
        return;
    }
    if (m_isStopped)
        return;
    @autoreleasepool
    {
        ESScreensaver_DoFrame(m_displayIdx);
    }
}
#endif

@end
