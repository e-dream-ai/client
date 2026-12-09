#import <IOKit/IOMapTypes.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import "ESWindow.h"
#import "ESScreensaver.h"
#import "FirstTimeSetupManager.h"
#import "clientversion.h"
#ifndef SCREEN_SAVER
#import "ScreensaverInstaller.h"
#endif

#include "client.h"
#include "client_mac.h"

@implementation ESWindow
{
    IOPMAssertionID noSleepAssertionIDUser;
    IOPMAssertionID noSleepAssertionIDSystem;
};

static __weak ESWindow* s_pWindow = nil;
static NSMutableArray<ESWindow*>* s_ExtraWindows;

static void ShowPreferencesCallback()
{
    dispatch_async(dispatch_get_main_queue(), ^{
        [s_pWindow showPreferences:nil];
    });
}

static void ShowFirstTimeSetupCallback()
{
    [[FirstTimeSetupManager sharedManager] showFirstTimeSetupIfNeeded];
}

// The same path as Cmd-Q. Called from the socket thread, so hop to the main thread.
static void QuitCallback()
{
    dispatch_async(dispatch_get_main_queue(), ^{
        [[NSApplication sharedApplication] terminate:nil];
    });
}

- (void)awakeFromNib // was - (NSWindow *)window
{
    if (g_Log) g_Log->Info("Awake from nib");
    self.delegate = self;

    NSRect frame = [self contentRectForFrameRect:self.frame];

    mInSheet = NO;

    mFullScreenWindow = nil;

    mIsFullScreen = NO;

    mOriginalWindow = nil;

    mBlackingWindows = nil;

    
    frame.size.width = 1280;
    frame.size.height = 720;
    
    // Note: aspect ratio is enforced dynamically in windowWillResize:toSize: method
    // This allows the setting to take effect immediately without requiring a restart

    mBlackouMonitors =
        ESScreensaver_GetBoolSetting("settings.player.blackout_monitors", true);

    //[self setFrame:[self frameRectForContentRect:frame] display:NO];
    //[self setFrame:NSScreen.mainScreen.visibleFrame display:NO];
    frame.origin.x = [NSScreen mainScreen].frame.size.width / 2 - 640;
    frame.origin.y = [NSScreen mainScreen].frame.size.height / 2 - 360;
    [self setFrame:frame display:YES];

    [self makeKeyWindow];

    self.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;

    s_ExtraWindows = [[NSMutableArray alloc] init];
    [s_ExtraWindows addObject:self];

    s_pWindow = self;
    ESSetShowPreferencesCallback(ShowPreferencesCallback);
    ESSetShowFirstTimeSetupCallback(ShowFirstTimeSetupCallback);
    ESSetQuitCallback(QuitCallback);
    
    // Install and select the screensaver at start, the first run included: both
    // settings are on unless turned off in Settings, as on Windows. Only in the
    // app, not in the screensaver itself, and not in isolated test runs, which
    // must not touch the real install (CanSetSystemScreensaver on Windows).
#ifndef SCREEN_SAVER
    if (PlatformUtils::GetDataDirOverride().empty()) {
        if (g_Log) g_Log->Info("Will check for install");
        if (ESScreensaver_GetBoolSetting("settings.app.auto_install_screensaver", true)) {
            if (g_Log) g_Log->Info("Auto install enabled");
            [[ScreensaverInstaller sharedInstaller] installScreensaverIfNeeded];
        }

        // Enable screensaver if needed
        if (ESScreensaver_GetBoolSetting("settings.app.keep_screensaver_enabled", true)) {
            if (g_Log) g_Log->Info("Keep screensaver enabled preference is set");
            [[ScreensaverInstaller sharedInstaller] enableScreensaverIfNeeded];
        }
    }
#endif

    // The dialogs show these with AppKit, which leaves a missing or damaged image blank
    // without a word; say which one here. The OSD's images are checked as they load
    // (CImage::LoadPNG).
    for (NSString* name in @[ @"logo", @"play-playlist" ]) {
        NSImage* image = [[NSBundle bundleForClass:[self class]] imageForResource:name];
        if (!image || !image.isValid)
            if (g_Log) g_Log->Error("Dialog image %s.png is missing or damaged", name.UTF8String);
    }

    [self makeFirstResponder:self->mESView];
    [self initWindowProperties];
}

- (void)initWindowProperties
{
    //    NSWindowCollectionBehavior behavior = [self collectionBehavior];
    //    behavior &= ~NSWindowCollectionBehaviorFullScreenAuxiliary;
    //    [self setCollectionBehavior:behavior];
    //    NSRect winFrame = frame;
    //    winFrame.origin = CGPointMake(winFrame.origin.x + screen.frame.origin.x, winFrame.origin.y + screen.frame.origin.y);
    //    [window setFrame:winFrame display:YES];
    ESScreensaverView* esView =
        [[ESScreensaverView alloc] initWithFrame:self.frame isPreview:NO];

    if (esView != nil)
    {
        self.contentView = esView;

        esView.autoresizingMask = (NSViewWidthSizable | NSViewHeightSizable);

        [esView setAutoresizesSubviews:YES];


        [self makeFirstResponder:esView];

        // Hide the player view if the first-time wizard will be shown — auth runs from
        // inside startAnimation and triggers the wizard, so we have to start the player
        // for the wizard to appear, but we don't want video flashing behind the sheet.
        // FirstTimeSetupManager.handleSheetCompletion unhides it after the wizard closes.
        bool firstTimeSetupCompleted =
            ESScreensaver_GetBoolSetting("settings.app.firsttimesetup", false);
        if (!firstTimeSetupCompleted)
        {
            self.backgroundColor = [NSColor blackColor];
            esView.hidden = YES;
        }

        [self makeKeyAndOrderFront:nil];

        [esView startAnimation];

#ifndef SCREEN_SAVER
        // --fullscreen (for test scripts, like Windows and Linux): start fullscreen.
        // Deferred a turn of the run loop, since AppKit ignores toggleFullScreen on a
        // window that isn't on screen yet.
        if ([[NSProcessInfo processInfo].arguments containsObject:@"--fullscreen"])
        {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!self.isFullScreen)
                    [self switchFullScreen:self];
            });
        }
#endif


    }
    self.delegate = self;
    self->mESView = esView;
}

- (void)switchFullScreen:(id)sender
{
    [self toggleFullScreen:sender];
}

- (void)toggleFullScreen:(id)sender
{
    //ESScreensaver_InitClientStorage();

    if (ESScreensaver_GetBoolSetting("settings.player.preserve_AR", true)) {
        // Calculate current screen aspect ratio
        float screenW = self.screen.frame.size.width;
        float screenH = self.screen.frame.size.height;
        float screenAR = screenW / screenH;

        // "Rotate on portrait displays": on a portrait screen the rotated dream
        // is 9:16, so the fullscreen content box must be allowed to be portrait
        // (otherwise it would stay a landscape strip and rotation couldn't fill).
        BOOL shouldRotate =
            ESScreensaver_GetBoolSetting("settings.player.rotate_portrait", false) &&
            (screenAR < 1.0f);
        float targetAR = shouldRotate ? (9.0f / 16.0f) : (16.0f / 9.0f);

        // set a fixed ratio on full screen
        if (screenAR > targetAR)
        {
            // Wider than the target box: constrain width.
            [self setMaxFullScreenContentSize:CGSizeMake(screenH * targetAR, screenH)];
        } else {
            // Taller than the target box: constrain height.
            [self setMaxFullScreenContentSize:CGSizeMake(screenW, screenW / targetAR)];
        }
    } else {
        // Clear any previous constraint to allow full stretch
        [self setMaxFullScreenContentSize:NSMakeSize(FLT_MAX, FLT_MAX)];
    }

    //ESScreensaver_DeinitClientStorage();

    [super toggleFullScreen:sender];
}

// These used to call toggleFullScreen: on every window in s_ExtraWindows, which holds this
// one, in the middle of its own transition (code review M3).
- (void)windowWillEnterFullScreen:(NSNotification*)notification
{
    [self windowDidResize:notification];
}

- (void)windowWillExitFullScreen:(NSNotification*)notification
{
    [self windowDidResize:notification];
}

// Keeps the display and the system awake while fullscreen. Made here, and released in
// windowDidExitFullScreen:, rather than in toggleFullScreen:, which can run more than once
// for one transition: a second pair of assertions overwrote the IDs of the first, which was
// never released, so the display could no longer sleep (code review M3).
- (void)windowDidEnterFullScreen:(NSNotification*)notification
{
    mIsFullScreen = true;
    ESScreensaver_SetIsFullScreen(mIsFullScreen);
    g_Log->Info("Entered fullscreen");
    if (noSleepAssertionIDUser == kIOPMNullAssertionID)
        IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleDisplaySleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("Full Screen Video (e-dream)"),
                                    &noSleepAssertionIDUser);
    if (noSleepAssertionIDSystem == kIOPMNullAssertionID)
        IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep,
                                    kIOPMAssertionLevelOn,
                                    CFSTR("Full Screen Video (e-dream)"),
                                    &noSleepAssertionIDSystem);
}

- (void)windowDidExitFullScreen:(NSNotification*)notification
{
    mIsFullScreen = false;
    ESScreensaver_SetIsFullScreen(mIsFullScreen);
    g_Log->Info("Left fullscreen");
    [self releaseSleepAssertions];
}

- (void)releaseSleepAssertions
{
    if (noSleepAssertionIDUser != kIOPMNullAssertionID)
        IOPMAssertionRelease(noSleepAssertionIDUser);
    if (noSleepAssertionIDSystem != kIOPMNullAssertionID)
        IOPMAssertionRelease(noSleepAssertionIDSystem);
    noSleepAssertionIDUser = kIOPMNullAssertionID;
    noSleepAssertionIDSystem = kIOPMNullAssertionID;
}
/*
        Black out all screens except fullscreen screen
 */
- (void)blackScreensExcept:(NSScreen*)fullscreen
{
    if (mBlackingWindows != nil)
    {
        mBlackingWindows = nil;
    }

    mBlackingWindows =
        [[NSMutableArray alloc] initWithCapacity:[NSScreen screens].count];

    unsigned int i;
    NSWindow* win;
    NSRect fs_rect;
    for (i = 0; i < [NSScreen screens].count; i++)
    {

        NSScreen* actScreen = NSScreen.screens[i];

        if (actScreen == nil || fullscreen == actScreen)
            continue;

        // when blacking the main screen, hide the menu bar and dock
        if (actScreen == [NSScreen mainScreen])
            [NSApplication sharedApplication].presentationOptions =
                NSApplicationPresentationFullScreen |
                NSApplicationPresentationAutoHideDock |
                NSApplicationPresentationAutoHideMenuBar;

        fs_rect = actScreen.frame;
        fs_rect.origin = NSZeroPoint;
        win = [[NSWindow alloc] initWithContentRect:fs_rect
                                          styleMask:NSWindowStyleMaskBorderless
                                            backing:NSBackingStoreBuffered
                                              defer:NO
                                             screen:NSScreen.screens[i]];
        win.backgroundColor = [NSColor blackColor];
        win.level = NSScreenSaverWindowLevel;
        [win orderFront:nil];

        // if ([[AppController sharedController] animateInterface])
        [self fadeWindow:win withEffect:NSViewAnimationFadeInEffect];

        [mBlackingWindows addObject:win];
    }
}

/*
        Remove black out windows
 */
- (void)unblackScreens
{
    if (mBlackingWindows == nil)
        return;

    unsigned int i;
    for (i = 0; i < mBlackingWindows.count; i++)
    {
        /*if (![[AppController sharedController] animateInterface])
                [[mBlackingWindows objectAtIndex:i] close];
        else*/
        [self fadeWindow:mBlackingWindows[i]
              withEffect:NSViewAnimationFadeOutEffect];
    }

    mBlackingWindows = nil;
}

/*
        Animate window fading in/out
*/
- (void)fadeWindow:(NSWindow*)window withEffect:(NSString*)effect
{

    NSViewAnimation* anim;
    NSMutableDictionary* animInfo;

    animInfo = [NSMutableDictionary dictionaryWithCapacity:2];
    animInfo[NSViewAnimationTargetKey] = window;
    animInfo[NSViewAnimationEffectKey] = effect;

    anim = [[NSViewAnimation alloc] initWithViewAnimations:@[ animInfo ]];
    anim.animationBlockingMode = NSAnimationNonblockingThreaded;
    anim.animationCurve = NSAnimationEaseIn;
    anim.duration = 0.3;

    [anim startAnimation];
}

- (void)fullscreenWindowMoved:(NSNotification*)__unused notification
{
    // triggered when fullscreen window changes spaces
    NSRect screen_frame = mFullScreenWindow.screen.frame;
    [mFullScreenWindow setFrame:screen_frame display:YES animate:NO];
}

- (void)windowWillClose:(NSNotification*)__unused notification
{
    if (mESView != nil)
    {
        [mESView stopAnimation];
    }
}

// The first-time setup sheet is opening over this window: stop playing and downloading
// behind it, as showPreferences does for the settings. Does nothing before the player starts.
- (void)pauseForSetupSheet
{
    [mESView pauseAnimationForSheet];
    g_ContentDownloader().m_gDownloader.SetPaused(true);
}

// The setup sheet closed. FirstTimeSetupManager restarts the player from scratch when the
// user signed in or skipped; this resumes it in any other case, and downloads in all.
- (void)resumeFromSetupSheet
{
    g_ContentDownloader().m_gDownloader.SetPaused(false);
    [mESView resumeAnimationFromSheet];
}

- (BOOL)showPreferences:(id)__unused sender
{
    //@TODO: is the full screen check needed? disabling for now
    if (/*!mIsFullScreen &&*/ mESView && [mESView hasConfigureSheet])
    {
        // Pause animation only (no full shutdown). Closing the sheet will resume.
        [mESView pauseAnimationForSheet];
        // No new downloads while the settings are open: they could change the storage
        // limit or the content folder under a download. One under way finishes.
        g_ContentDownloader().m_gDownloader.SetPaused(true);

        mInSheet = YES;
        [self beginSheet:[mESView configureSheet]
            completionHandler:^(NSModalResponse returnCode) {
                [self didEndSheet:[self->mESView configureSheet]
                       returnCode:returnCode
                      contextInfo:nil];
            }];
    }
    return YES;
}

- (void)didEndSheet:(NSWindow*)sheet
         returnCode:(NSModalResponse)__unused returnCode
        contextInfo:(void*)__unused contextInfo
{
    [sheet orderOut:self];

    mInSheet = NO;
    g_ContentDownloader().m_gDownloader.SetPaused(false);

    // Restore key window so Metal view gets draw callbacks and OSD/HUD render correctly after sheet
    [self makeKeyWindow];
    [self orderFront:nil];

    // Adjust window size to match aspect ratio setting if it changed
    if (!mIsFullScreen && ESScreensaver_GetBoolSetting("settings.player.preserve_AR", true)) {
        // Get current content size
        NSRect contentRect = [self contentRectForFrameRect:self.frame];
        
        // Calculate new height based on 16:9 aspect ratio
        CGFloat newHeight = contentRect.size.width * 9.0f / 16.0f;
        contentRect.size.height = newHeight;
        
        // Convert back to frame and set it
        NSRect newFrame = [self frameRectForContentRect:contentRect];
        newFrame.origin = self.frame.origin;  // Keep the window position
        [self setFrame:newFrame display:YES animate:YES];
    }

    if (mESView != nil)
    {
        // If we resumed from sheet, do NOT call startAnimation — it would call AddGraphicsContext
        // again and add a second display, retriggering full startup (Hello, playlist fetch, etc.).
        BOOL didResume = [mESView resumeAnimationFromSheet];
        if (!didResume)
            [mESView startAnimation];  // Sheet was opened before start; start now
        [mESView windowDidResize];
        [mESView setNeedsDisplay:YES];
    }
}

- (NSSize)windowWillResize:(NSWindow*)sender toSize:(NSSize)frameSize
{
    // Only enforce aspect ratio if the setting is enabled and not in fullscreen
    if (!mIsFullScreen && ESScreensaver_GetBoolSetting("settings.player.preserve_AR", true)) {
        // Get the content rect for the proposed frame size
        NSRect contentRect = [sender contentRectForFrameRect:NSMakeRect(0, 0, frameSize.width, frameSize.height)];
        
        // Calculate new height based on 16:9 aspect ratio
        CGFloat newHeight = contentRect.size.width * 9.0f / 16.0f;
        contentRect.size.height = newHeight;
        
        // Convert back to frame size
        NSRect newFrame = [sender frameRectForContentRect:contentRect];
        return newFrame.size;
    }
    
    return frameSize;
}

- (void)windowDidResize:(NSNotification*)__unused notification
{
    if (mInSheet)
        return;

    if (mESView != nil)
        [mESView windowDidResize];
}


- (BOOL)canBecomeKeyWindow
{
    return YES;
}

- (ESWindow*)originalWindow
{
    return mOriginalWindow;
}

- (void)setOriginalWindow:(ESWindow*)window
{
    mOriginalWindow = window;
}

- (BOOL)isFullScreen
{
    return mIsFullScreen;
}

- (BOOL)performKeyEquivalent:(NSEvent*)ev
{
    // Handle Command+W to close window
    if (([ev modifierFlags] & NSEventModifierFlagCommand) && [[ev charactersIgnoringModifiers] isEqualToString:@"w"])
    {
        [self performClose:self];
        return YES;
    }
    return [super performKeyEquivalent:ev];
}

- (void)keyDown:(NSEvent*)ev
{
    BOOL handled = NO;

    NSString* characters = ev.charactersIgnoringModifiers;
    unsigned int characterIndex,
        characterCount = (unsigned int)characters.length;

    for (characterIndex = 0; characterIndex < characterCount; characterIndex++)
    {
        unichar c = [characters characterAtIndex:characterIndex];
        switch (c)
        {
            /*case 0x1B: //ESC key
                    {
        BOOL isFS = (([[NSApplication sharedApplication]
        currentSystemPresentationOptions] & NSApplicationPresentationFullScreen)
        == NSApplicationPresentationFullScreen);

        if ( isFS )
                            {
                                    [self switchFullScreen:self];
                            }
                    }
                    handled = YES;
                    break;*/

        default:
            break;
        }
    }

    // If we didn't handle the key press, send it to the parent class
    if (handled == NO)
        [super keyDown:ev];
}


- (IBAction)newWindow:(id)sender
{
    ESWindow* window = [[ESWindow alloc]
        initWithContentRect:CGRectMake(self.frame.origin.x + 50,
                                       self.frame.origin.y - 50, 1280, 720)
                  styleMask:NSWindowStyleMaskTitled |
                            NSWindowStyleMaskResizable |
                            NSWindowStyleMaskClosable |
                            NSWindowStyleMaskMiniaturizable |
                            NSWindowStyleMaskFullSizeContentView
                    backing:NSBackingStoreBuffered
                      defer:NO];
    [window initWindowProperties];
    [s_ExtraWindows addObject:window];
}

- (IBAction)openRemoteControl:(id)sender {
    g_Log->Info("Open Remote");
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/rc"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/rc"]];
#endif
}

- (IBAction)openBrowsePlaylist:(id)sender {
    g_Log->Info("Browse Playlists");
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/playlists"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/playlists"]];
#endif
}

- (IBAction)goToHelpPage:(id)sender {
    g_Log->Info("Open Help Page");
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/help"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/help"]];
#endif
}

@end

#ifndef SCREEN_SAVER
// About box: show "Version X" once (not "Version X (X)") with the git
// revision on a second line, e.g. 0.16.1-12-gc7171648-dirty (#662).
@implementation NSApplication (InfinidreamAbout)

- (IBAction)showInfinidreamAboutPanel:(id)sender
{
    NSString* revision =
        [NSString stringWithUTF8String:PlatformUtils::GetGitRevision().c_str()];
    NSMutableParagraphStyle* style = [[NSMutableParagraphStyle alloc] init];
    style.alignment = NSTextAlignmentCenter;
    style.paragraphSpacing = 6;
    NSMutableAttributedString* credits = [[NSMutableAttributedString alloc]
        initWithString:[revision stringByAppendingString:@"\n"]
            attributes:@{
                NSFontAttributeName : [NSFont systemFontOfSize:NSFont.smallSystemFontSize],
                NSForegroundColorAttributeName : NSColor.secondaryLabelColor,
                NSParagraphStyleAttributeName : style,
            }];
    // Passing credits replaces the panel's default Credits.html, so append it.
    NSURL* creditsURL = [NSBundle.mainBundle URLForResource:@"Credits"
                                              withExtension:@"html"];
    if (creditsURL)
    {
        NSAttributedString* html =
            [[NSAttributedString alloc] initWithURL:creditsURL
                                            options:@{}
                                 documentAttributes:nil
                                              error:nil];
        if (html)
        {
            // Drop the trailing newline(s) the HTML import adds, which leave
            // a blank line at the bottom of the credits.
            NSMutableAttributedString* trimmed = [html mutableCopy];
            NSCharacterSet* ws = NSCharacterSet.whitespaceAndNewlineCharacterSet;
            while (trimmed.length &&
                   [ws characterIsMember:[trimmed.string characterAtIndex:trimmed.length - 1]])
                [trimmed deleteCharactersInRange:NSMakeRange(trimmed.length - 1, 1)];
            // The HTML has no font, so it imports as Times; use the panel's
            // system font instead. Link attributes are kept.
            [trimmed addAttributes:@{
                NSFontAttributeName : [NSFont systemFontOfSize:NSFont.smallSystemFontSize],
                NSParagraphStyleAttributeName : style,
            }
                             range:NSMakeRange(0, trimmed.length)];
            // HTML text imports as full-brightness label color; match the
            // revision line. Links keep their own color.
            [trimmed enumerateAttribute:NSLinkAttributeName
                                inRange:NSMakeRange(0, trimmed.length)
                                options:0
                             usingBlock:^(id link, NSRange range, BOOL*) {
                                 if (!link)
                                     [trimmed addAttribute:NSForegroundColorAttributeName
                                                     value:NSColor.secondaryLabelColor
                                                     range:range];
                             }];
            [credits appendAttributedString:trimmed];
        }
    }
    NSMutableDictionary* options = [@{
        NSAboutPanelOptionVersion : @"",
        NSAboutPanelOptionCredits : credits,
    } mutableCopy];
    // The app icon is drawn as a rounded square on recent macOS; show the
    // round logo on a transparent background instead.
    NSImage* logo = [NSImage imageNamed:@"logo"];
    if (logo)
        options[NSAboutPanelOptionApplicationIcon] = logo;
    [self orderFrontStandardAboutPanelWithOptions:options];
}

@end
#endif
