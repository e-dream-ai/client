#import <ScreenSaver/ScreenSaver.h>

#include <atomic>

#if USE_METAL
#import "ESMetalView.h"
#else
#import "ESOpenGLView.h"
#endif
#import "ESConfiguration.h"
#import "Sparkle/Sparkle.h"

@class EDreamUpdaterDelegate;

@interface ESScreensaverView
#ifdef SCREEN_SAVER
    : ScreenSaverView
#else
    : NSView
#endif
      <SPUUpdaterDelegate,
       SPUStandardUserDriverDelegate
#ifdef USE_METAL
#ifdef SCREEN_SAVER
       ,
       ESMetalViewDelegate
#else  /*SCREEN_SAVER*/
       ,
       MTKViewDelegate
#endif /*SCREEN_SAVER*/
#endif /*USE_METAL*/
       >
{
    // So what do you need to make an OpenGL screen saver? Just an NSOpenGLView
    // (or subclass thereof) So we'll put one in here.
    NSRect theRect;
#if USE_METAL
#ifdef SCREEN_SAVER
    ESMetalView* view;
#else
    MTKView* view;
#endif /*SCREEN_SAVER*/
#else  /*USE_METAL*/
    ESOpenGLView* view;
#endif /*USE_METAL*/
    NSTimer* animationTimer;
    std::atomic<bool> m_isStopped;

    BOOL m_isPreview;

    BOOL m_isFullScreen;

#ifdef SCREEN_SAVER
    BOOL m_isHidden;
#endif

    ESConfiguration* m_config;

    SPUStandardUpdaterController* m_updater;
    SPUUpdater* m_sparkleUpdater;  // Direct updater reference for screensaver
    SPUStandardUserDriver* m_sparkleUserDriver;  // For screensaver: access activeUpdateAlert to hide Skip button
    BOOL m_updateAvailable;  // Track if Sparkle found a valid update
}

- (id)initWithFrame:(NSRect)frame isPreview:(BOOL)isPreview;
- (void)startAnimation;
- (void)stopAnimation;
/// Pause animation and frame thread without full shutdown (e.g. for Preferences sheet). Use resumeAnimationFromSheet to resume.
- (void)pauseAnimationForSheet;
/// Resume after pauseAnimationForSheet. Returns YES if it resumed, NO if no-op (caller should call startAnimation only when NO).
- (BOOL)resumeAnimationFromSheet;
#ifndef SCREEN_SAVER
/// Shuts the engine down if it's still running, paused for the settings sheet or not. Call
/// on the main thread before any exit() that doesn't go through -[NSApplication terminate:].
+ (void)shutDownEngineBeforeExit;
#endif
- (void)animateOneFrame;

- (BOOL)hasConfigureSheet;
- (NSWindow*)configureSheet;
- (void)flagsChanged:(NSEvent*)ev;
- (void)keyDown:(NSEvent*)ev;

- (void)_beginThread;
- (void)_endThread;

- (void)windowDidResize;

- (void)updaterWillRelaunchApplication:(SPUUpdater*)updater;

- (BOOL)fullscreen;
- (void)setFullScreen:(BOOL)fullscreen;

#ifndef SCREEN_SAVER
- (void)checkForUpdates:(id)sender;
- (SPUStandardUpdaterController*)updaterController;
- (void)connectCheckForUpdatesMenuItem;
#endif

- (BOOL)isUpdateAvailable;

@end
