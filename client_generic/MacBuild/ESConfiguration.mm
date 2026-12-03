#import "ESConfiguration.h"
#import "ESScreensaver.h"
#import "clientversion.h"
#ifndef SCREEN_SAVER
#import "ScreensaverInstaller.h"
#endif

#include "EDreamClient.h"
#include "ServerConfig.h"
#include "PlatformUtils.h"
#include "CacheManager.h"
#include "ContentDownloader.h"
#include "PathManager.h"
#include "Settings.h"

#include <atomic>
#include <memory>

#include "MagicLinkAuthAlertsApple.inl"

//using namespace ContentDownloader;

@interface ESConfiguration () <NSTextFieldDelegate>
{
    id m_escapeMonitor;
    id m_textChangeObserver;
    NSArray* m_savedValues;  // the settings as loaded or saved: OK is on when they differ
    void (^m_cancelMove)(void);  // the Cancel button of a content folder move
}
@end

@implementation ESConfiguration

- (IBAction)ok:(id)__unused sender
{
    if (!okButton.isEnabled)
        return;
    if (m_checkingLogin || m_confirming)
        return;

    // Ask before a lower storage limit deletes dreams, then before changing the content
    // folder (#603). Either can be cancelled, which leaves the settings open.
    m_confirming = YES;
    __weak ESConfiguration* weakSelf = self;
    [self confirmStorageLimitThen:^{
        [weakSelf confirmContentFolderThen:^{
            [weakSelf closeSavingSettings];
        }];
    }];
}

- (void)closeSavingSettings
{
    m_confirming = NO;
    [self saveSettings];
    [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
}

// MARK: Disk tab (#603)

// The limit can only be typed when Unlimited isn't selected.
- (void)cacheTypeChanged:(id)__unused sender
{
    cacheSizeField.enabled = (cacheTypeMatrix.selectedCell.tag != 0);
    [self updateOKButton];
}

static NSString* FormatBytes(std::uintmax_t bytes)
{
    return [NSByteCountFormatter stringFromByteCount:(long long)bytes
                                          countStyle:NSByteCountFormatterCountStyleFile];
}

static std::filesystem::path PathFromField(NSTextField* field)
{
    NSString* path = field.stringValue.stringByStandardizingPath;
    return path.length ? std::filesystem::path(path.UTF8String) : std::filesystem::path();
}

static NSString* StoredContentFolder()
{
    return ((__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
                "settings.content.sheepdir", ""))
        .stringByStandardizingPath;
}

- (void)setRedText:(NSTextField*)field to:(const std::string&)text
{
    field.stringValue = [NSString stringWithUTF8String:text.c_str()];
    field.hidden = text.empty();
}

// The red lines: a disk problem the downloader found, and a problem with the content
// folder, either the one in use or the one just chosen.
- (void)updateDiskErrors
{
    // PathManager reads its folder once: not before the settings storage is up, or it
    // would keep a wrong one. (Root() is "?" until then.)
    if (g_Settings()->Root() == "?")
        return;

    std::string diskError = g_ContentDownloader().m_gDownloader.DiskErrorText();

    std::string folderError;
    const std::filesystem::path chosen = PathFromField(contentFldr);
    NSString* stored = StoredContentFolder();
    if (!chosen.empty() && ![contentFldr.stringValue.stringByStandardizingPath isEqualToString:stored])
        folderError = Cache::PathManager::checkFolder(chosen);
    else
        folderError = Cache::PathManager::getInstance().folderError();

    // A folder that can't be written is the reason the downloader gives up too: say it once.
    if (!folderError.empty() &&
        g_ContentDownloader().m_gDownloader.GetDiskState() ==
            ContentDownloader::DreamDownloader::DiskState::Unwritable)
        diskError.clear();

    [self setRedText:diskErrorText to:diskError];
    [self setRedText:contentFolderErrorText to:folderError];
}

// A lower storage limit deletes the oldest dreams when saved: ask first.
- (void)confirmStorageLimitThen:(void (^)(void))next
{
    const bool unlimited = (cacheTypeMatrix.selectedCell.tag == 0);
    const int newLimitGB = cacheSizeField.intValue;
    const bool wasUnlimited =
        ESScreensaver_GetBoolSetting("settings.content.unlimited_cache", false) ||
        ESScreensaver_GetIntSetting("settings.content.cache_size", 10) <= 0;
    const int oldLimitGB = ESScreensaver_GetIntSetting("settings.content.cache_size", 10);

    // A limit of 0 means unlimited, and only a lower limit deletes anything.
    if (unlimited || newLimitGB <= 0 || (!wasUnlimited && newLimitGB >= oldLimitGB))
    {
        next();
        return;
    }

    const std::uintmax_t limitBytes = (std::uintmax_t)newLimitGB * 1024 * 1024 * 1024;
    const auto estimate = Cache::CacheManager::getInstance().estimateEviction(limitBytes);
    if (estimate.dreams == 0)
    {
        next();
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = @"Delete downloaded dreams?";
    alert.informativeText = [NSString
        stringWithFormat:@"A storage limit of %d GB deletes about %zu %@ (%@), oldest first. "
                          "They download again when they next play.",
                         newLimitGB, estimate.dreams, estimate.dreams == 1 ? @"dream" : @"dreams",
                         FormatBytes(estimate.bytes)];
    NSButton* deleteButton = [alert addButtonWithTitle:@"Delete Dreams"];
    deleteButton.hasDestructiveAction = YES;
    [alert addButtonWithTitle:@"Cancel"];

    [alert beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
        if (response == NSAlertFirstButtonReturn)
            next();
        else
            self->m_confirming = NO;
    }];
}

- (void)showContentFolderError:(NSString*)message
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = @"Can't use that content folder";
    alert.informativeText = message;
    [alert addButtonWithTitle:@"OK"];
    [alert beginSheetModalForWindow:self.window completionHandler:nil];
}

- (void)revertContentFolder
{
    contentFldr.stringValue = StoredContentFolder().stringByAbbreviatingWithTildeInPath;
    [self fixFlockSize];
    [self updateDiskErrors];
    [self updateOKButton];
    m_confirming = NO;
}

// A new content folder takes effect on a restart, after its dreams are moved there or
// not, as the user chooses.
- (void)confirmContentFolderThen:(void (^)(void))next
{
    NSString* chosenString = contentFldr.stringValue.stringByStandardizingPath;
    if (chosenString.length == 0 || [chosenString isEqualToString:StoredContentFolder()])
    {
        next();
        return;
    }

    const std::filesystem::path to = PathFromField(contentFldr);
    const std::filesystem::path from = Cache::PathManager::getInstance().rootPath();

    // The folder in use (the default one, when the chosen one went missing): nothing to
    // move, and no restart needed.
    if (Cache::PathManager::sameFolder(from, to))
    {
        next();
        return;
    }

    if (const std::string error = Cache::PathManager::checkFolder(to); !error.empty())
    {
        [self showContentFolderError:[NSString stringWithUTF8String:error.c_str()]];
        m_confirming = NO;
        return;
    }

    NSString* toName = chosenString.stringByAbbreviatingWithTildeInPath;
    NSString* fromName =
        [NSString stringWithUTF8String:from.string().c_str()].stringByAbbreviatingWithTildeInPath;

    NSAlert* alert = [[NSAlert alloc] init];
    if (Cache::PathManager::hasContent(to))
    {
        // Dreams can't be merged into another collection, so it's that folder as it is.
        alert.messageText = @"Switch to a folder that already has dreams?";
        alert.informativeText = [NSString
            stringWithFormat:@"%@ already has infinidream dreams in it. infinidream will "
                              "restart and use them. The dreams in %@ stay there.",
                             toName, fromName];
        [alert addButtonWithTitle:@"Switch and Restart"];
        [alert addButtonWithTitle:@"Cancel"];
        [alert beginSheetModalForWindow:self.window
                      completionHandler:^(NSModalResponse response) {
            if (response == NSAlertFirstButtonReturn)
                [self saveAndRestart];
            else
                [self revertContentFolder];
        }];
        return;
    }

    if (const std::string error = Cache::PathManager::checkMoveDestination(from, to); !error.empty())
    {
        [self showContentFolderError:[NSString stringWithUTF8String:error.c_str()]];
        m_confirming = NO;
        return;
    }

    // What the move takes: a lower storage limit deletes dreams first.
    std::uintmax_t size = Cache::PathManager::contentSize(from);
    if (const std::uintmax_t limit = [self formStorageLimitBytes])
        size -= std::min(size, Cache::CacheManager::getInstance().estimateEviction(limit).bytes);
    alert.messageText = @"Move your dreams to the new folder?";
    alert.informativeText = [NSString
        stringWithFormat:@"“Move” takes your downloaded dreams (%@) to %@.\n\n"
                          "“Use As Is” starts there with no dreams and leaves them in %@.\n\n"
                          "Either way, infinidream restarts to use the new folder.",
                         FormatBytes(size), toName, fromName];
    [alert addButtonWithTitle:@"Move"];
    [alert addButtonWithTitle:@"Use As Is"];
    [alert addButtonWithTitle:@"Cancel"];
    [alert beginSheetModalForWindow:self.window
                  completionHandler:^(NSModalResponse response) {
        if (response == NSAlertFirstButtonReturn)
            [self moveContentFrom:from to:to];
        else if (response == NSAlertSecondButtonReturn)
            [self saveAndRestart];
        else
            [self revertContentFolder];
    }];
}

// The storage limit the form will save, in bytes; 0 for unlimited.
- (std::uintmax_t)formStorageLimitBytes
{
    const int gb = cacheSizeField.intValue;
    if (cacheTypeMatrix.selectedCell.tag == 0 || gb <= 0)
        return 0;
    return (std::uintmax_t)gb * 1024 * 1024 * 1024;
}

// Moves the dreams on a background thread behind a progress sheet; on success saves the
// settings and restarts, otherwise says why and leaves everything as it was.
- (void)moveContentFrom:(std::filesystem::path)from to:(std::filesystem::path)to
{
    const std::uintmax_t limit = [self formStorageLimitBytes];
    // Nothing may write to the folder while it moves. The player is already paused for
    // the settings.
    auto& downloader = g_ContentDownloader().m_gDownloader;
    const bool wasDownloading = downloader.IsRunning();
    downloader.StopFindingDreams();
    Cache::PathManager::getInstance().setContentMoving(true);

    NSPanel* panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 400, 110)
                                                styleMask:NSWindowStyleMaskTitled
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    NSTextField* label = [NSTextField labelWithString:@"Moving dreams…"];
    label.frame = NSMakeRect(20, 72, 360, 18);
    NSProgressIndicator* bar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(20, 48, 360, 20)];
    bar.style = NSProgressIndicatorStyleBar;
    bar.indeterminate = YES;
    bar.minValue = 0;
    bar.maxValue = 1;
    [bar startAnimation:nil];
    NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:nil action:nil];
    cancel.frame = NSMakeRect(290, 10, 96, 32);
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    cancel.target = self;
    cancel.action = @selector(cancelContentMove:);
    m_cancelMove = ^{
        cancelled->store(true);
        label.stringValue = @"Cancelling…";
        cancel.enabled = NO;
    };
    [panel.contentView addSubview:label];
    [panel.contentView addSubview:bar];
    [panel.contentView addSubview:cancel];
    [self.window beginSheet:panel completionHandler:nil];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        // A lower storage limit, which OK already asked about, deletes dreams before the
        // move rather than after it, so the move takes only what's kept: otherwise it may
        // not fit in the new folder when the dreams to keep would.
        if (limit)
            Cache::CacheManager::getInstance().resizeCache(limit);
        const auto result = Cache::PathManager::moveContent(
            from, to, [cancelled, bar, label](std::uintmax_t done, std::uintmax_t total) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (cancelled->load())
                        return;
                    bar.indeterminate = NO;
                    bar.doubleValue = total ? (double)done / (double)total : 1.0;
                    label.stringValue = [NSString
                        stringWithFormat:@"Moving dreams… %@ of %@", FormatBytes(done),
                                         FormatBytes(total)];
                });
                return !cancelled->load();
            });

        dispatch_async(dispatch_get_main_queue(), ^{
            self->m_cancelMove = nil;
            [self.window endSheet:panel];
            [panel orderOut:nil];
            if (result.ok)
            {
                [self saveAndRestart];
                return;
            }
            Cache::PathManager::getInstance().setContentMoving(false);
            if (wasDownloading)
                g_ContentDownloader().m_gDownloader.FindDreamsToDownload();
            self->m_confirming = NO;
            if (!result.cancelled)
                [self showContentFolderError:[NSString stringWithUTF8String:result.error.c_str()]];
        });
    });
}

- (void)cancelContentMove:(id)__unused sender
{
    if (m_cancelMove)
        m_cancelMove();
}

// Saves the settings, the new content folder among them, and restarts to use it. The
// content folder is only read at startup.
- (void)saveAndRestart
{
    [self saveSettings];
    g_Settings()->Storage()->Commit();
    g_Log->Info("Content folder changed; restarting");

#ifdef SCREEN_SAVER
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"The screensaver will restart";
    alert.informativeText = @"It restarts to use the new content folder.";
    [alert addButtonWithTitle:@"OK"];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse) {
        dispatch_async(dispatch_get_main_queue(), ^{
            exit(0);
        });
    }];
#else
    // Open the app again once this copy has quit and let go of its instance lock.
    NSString* appPath = NSBundle.mainBundle.bundlePath;
    NSString* pid = [NSString stringWithFormat:@"%d", NSProcessInfo.processInfo.processIdentifier];
    NSTask* task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    task.arguments = @[ @"-c", @"while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; exec /usr/bin/open \"$2\"",
                        @"sh", pid, appPath ];
    NSError* error = nil;
    if (![task launchAndReturnError:&error])
        g_Log->Error("Couldn't arrange the restart: %s", error.localizedDescription.UTF8String);

    m_confirming = NO;
    [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp terminate:nil];
    });
#endif
}

// Closes without saving. The dialog reloads the saved settings when it opens again.
- (IBAction)cancel:(id)__unused sender
{
    if (!cancelButton.isEnabled || m_confirming)
        return;
    [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
}

// MARK: OK only when something changed

// Every value OK saves, except the email, which signing in saves itself.
- (NSArray*)editableValues
{
    return @[
        @(playerFPS.doubleValue), @(synchronizeVBL.state), @(preserveAR.state),
        @(rotatePortrait.state), @(syphonOutput.state), @(blackoutMonitors.state),
        @(useProxy.state), proxyHost.stringValue, proxyLogin.stringValue,
        proxyPassword.stringValue, contentFldr.stringValue.stringByStandardizingPath,
        @(cacheTypeMatrix.selectedCell.tag), @(cacheSizeField.intValue), @(debugLog.state),
        serverField.stringValue, @(installAndUpdateScreensaverButton.state),
        @(keepScreensaverEnabledButton.state),
    ];
}

- (void)rememberSavedValues
{
    m_savedValues = [self editableValues];
    [self updateOKButton];
}

- (void)updateOKButton
{
    okButton.enabled = m_savedValues && ![[self editableValues] isEqualToArray:m_savedValues];
}

- (IBAction)settingChanged:(id)__unused sender
{
    [self updateOKButton];
}

// Checkboxes with no action of their own report changes to settingChanged:.
- (void)watchCheckboxesIn:(NSView*)view
{
    for (NSView* subview in view.subviews)
    {
        if ([subview isKindOfClass:NSButton.class])
        {
            NSButton* button = (NSButton*)subview;
            if (!button.action)
            {
                button.target = self;
                button.action = @selector(settingChanged:);
            }
        }
        [self watchCheckboxesIn:subview];
    }
}

- (IBAction)installAndUpdateScreensaver:(id)sender {
#ifndef SCREEN_SAVER
    if (installAndUpdateScreensaverButton.state == NSControlStateValueOn) {
        [[ScreensaverInstaller sharedInstaller] installScreensaverIfNeeded];
    }
#endif
    [self updateOKButton];
}

- (IBAction)keepScreensaverEnabled:(id)sender {
    [self updateOKButton];
}

// Helper to show a message box
- (void)showErrorAlert:(NSString *)message {
    NSAlert *alert = [[NSAlert alloc] init];
    [alert setMessageText:@"Authentication Error"];
    [alert setInformativeText:message];
    [alert addButtonWithTitle:@"OK"];
    [alert beginSheetModalForWindow:self.window completionHandler:nil];
}

- (void)awakeFromNib // was - (NSWindow *)window
{
    // Escape cancels, closing the window without saving (#850, #603).
    // The OK button's key equivalent is Return once signed in, and
    // cancelOperation: alone isn't enough: a focused text field's editor
    // swallows Escape, and with the tab view focused nothing sends it.
    // So catch Escape before it is dispatched, but only for our own window,
    // which leaves alerts shown on top of it alone.
    if (!m_escapeMonitor)
    {
        __weak ESConfiguration* weakSelf = self;
        m_escapeMonitor = [NSEvent
            addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                         handler:^NSEvent*(NSEvent* event) {
                ESConfiguration* strongSelf = weakSelf;
                if (strongSelf && event.window == strongSelf.window &&
                    event.keyCode == 53 /* kVK_Escape */)
                {
                    [strongSelf cancel:nil];
                    return nil;
                }
                return event;
            }];
    }

    CFBundleRef bndl = CopyDLBundle_ex();

    // We preload system images, this gives us flat design in modern macOS
    redImage = [NSImage imageNamed:NSImageNameStatusUnavailable];
    yellowImage = [NSImage imageNamed:NSImageNameStatusPartiallyAvailable];
    greenImage = [NSImage imageNamed:NSImageNameStatusAvailable];

    CFRelease(bndl);

    m_checkTimer = nil;

    m_sentCode = false;

    emailTextField.cell.scrollable = NO;
    emailTextField.cell.wraps = NO;
    [emailTextField.cell setUsesSingleLineMode:YES];

    // Filter the verification code field to digits-only, max 6 chars
    // (mirrors CodeStepViewController on first startup).
    digitCodeTextField.delegate = self;

    // OK is on only when a setting differs from the saved one: watch the checkboxes
    // and typing in every field (the tab view keeps all tabs' views, so this finds them).
    for (NSTabViewItem* item in tabView.tabViewItems)
        [self watchCheckboxesIn:item.view];
    if (!m_textChangeObserver)
    {
        __weak ESConfiguration* weakSelf = self;
        m_textChangeObserver = [NSNotificationCenter.defaultCenter
            addObserverForName:NSControlTextDidChangeNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification* note) {
                ESConfiguration* strongSelf = weakSelf;
                if (strongSelf && [note.object isKindOfClass:NSView.class] &&
                    ((NSView*)note.object).window == strongSelf.window)
                    [strongSelf updateOKButton];
            }];
    }

    // We initially load the settings here, this avoid flickering of the ui
    [self loadSettings];
}


- (void)fixFlockSize
{
    const char* mp4path =
        contentFldr.stringValue.stringByStandardizingPath.UTF8String;

    if (mp4path != NULL && *mp4path)
    {

        size_t flockSize = ESScreensaver_GetFlockSizeMBs(mp4path, 0);
        NSString* str;
        if (flockSize < 1024)
        {
            str = [NSString
                stringWithFormat:@"It is currently using %ld MB", flockSize];
        }
        else
        {
            str = [NSString stringWithFormat:@"It is currently using %.02f GB",
                                             flockSize / 1024.];
        }

        flockSizeText.stringValue = str;
    }
}

- (void)updateAuthUI
{
    [self updateAuthUI:@"Please sign in."];
}

- (void)updateAuthUI:(NSString*)failMessage
{
    if (EDreamClient::IsLoggedIn())
    {
        loginStatusImage.image = self->greenImage;
        loginTestStatusText.stringValue =
            [NSString stringWithFormat:@"Signed in as %@", m_origNickname];
        m_loginWasSuccessful = YES;
        signInButton.title = @"Sign out";
        [signInButton setEnabled:true];

        [retryLoginButton setHidden:true];
        [createAccountButton setHidden:YES];
        [tabView setHidden:NO];

        [emailLabel setHidden:YES];
        [digitCodeLabel setHidden:YES];

        [emailTextField setHidden:YES];
        [digitCodeTextField setHidden:YES];

        [signInButton.superview setNeedsLayout:true];
    }
    else
    {
        if (!m_sentCode) {
            loginStatusImage.image = self->redImage;
            loginTestStatusText.stringValue = failMessage;
            m_loginWasSuccessful = NO;
            
            signInButton.title = @"Send code";
            [signInButton setEnabled:true];

            [retryLoginButton setHidden:false];
            [retryLoginButton setEnabled:false];
            [createAccountButton setHidden:false];

            [tabView setHidden:YES];

            [emailLabel setHidden:NO];
            [digitCodeLabel setHidden:NO];

            [emailTextField setHidden:NO];
            [emailTextField setEnabled:YES];
            [digitCodeTextField setHidden:NO];
            [digitCodeTextField setEnabled:NO];
            
            //[signInButton.superview setNeedsLayout:true];
        } else {
            loginStatusImage.image = self->yellowImage;
            loginTestStatusText.stringValue = @"Check your e-mail for confirmation code";
            m_loginWasSuccessful = NO;
            
            signInButton.title = @"Validate";
            // Only allow validating once a full 6-digit code is entered
            [signInButton setEnabled:(digitCodeTextField.stringValue.length == 6)];

            [retryLoginButton setHidden:false];
            [retryLoginButton setEnabled:true];
            [createAccountButton setHidden:false];

            [tabView setHidden:YES];

            [emailLabel setHidden:NO];
            [digitCodeLabel setHidden:NO];

            [emailTextField setHidden:NO];
            [emailTextField setEnabled:NO];
            [digitCodeTextField setHidden:NO];
            [digitCodeTextField setEnabled:YES];
        }
    }

    // Return goes to the default (blue) button: OK once signed in, otherwise Send
    // code / Validate. Escape cancels via the monitor in awakeFromNib.
    BOOL signedIn = EDreamClient::IsLoggedIn();
    okButton.keyEquivalent = signedIn ? @"\r" : @"";
    signInButton.keyEquivalent = signedIn ? @"" : @"\r";
}

- (void)cancelOperation:(id)sender
{
    [self cancel:sender];
}

- (void)connection:(NSURLConnection*)__unused connection
    didReceiveResponse:(NSURLResponse*)response
{
    // This method is called when the server has determined that it
    // has enough information to create the NSURLResponse.

    // It can be called multiple times, for example in the case of a
    // redirect, so each time we reset the data.

    // receivedData is an instance variable declared elsewhere.
    //[receivedData setLength:0];
    NSHTTPURLResponse* httpResponse = (NSHTTPURLResponse*)response;

    if (![httpResponse isKindOfClass:[NSHTTPURLResponse class]])
    {
#ifdef DEBUG
        NSLog(@"Unknown response type: %@", response);
#endif
        return;
    }

    int _statusCode = (int)httpResponse.statusCode;

    if (_statusCode == 200)
    {
    }
    else
    {
        loginStatusImage.image = redImage;
        loginTestStatusText.stringValue = @"Sign-in Failed :(";
    }
}

- (void)connection:(NSURLConnection*)__unused connection
    didReceiveData:(NSData*)data
{
    // Append the new data to receivedData.
    // receivedData is an instance variable declared elsewhere.
    [m_httpData appendData:data];
}

- (BOOL)connection:(NSURLConnection*)__unused connection
    canAuthenticateAgainstProtectionSpace:(NSURLProtectionSpace*)space
{
    return [space.authenticationMethod
        isEqualToString:NSURLAuthenticationMethodServerTrust];
}

- (void)connection:(NSURLConnection*)__unused connection
    didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge*)challenge
{

    if ([challenge.protectionSpace.authenticationMethod
            isEqualToString:NSURLAuthenticationMethodServerTrust])
    {
        NSURLCredential* credential = [NSURLCredential
            credentialForTrust:challenge.protectionSpace.serverTrust];
        [challenge.sender useCredential:credential
             forAuthenticationChallenge:challenge];
    }

    [challenge.sender
        continueWithoutCredentialForAuthenticationChallenge:challenge];
}


- (void)loadSettings
{
    playerFPS.doubleValue =
        ESScreensaver_GetDoubleSetting("settings.player.player_fps", 23.0);

    synchronizeVBL.state =
        ESScreensaver_GetBoolSetting("settings.player.vbl_sync", false);

    preserveAR.state =
        ESScreensaver_GetBoolSetting("settings.player.preserve_AR", false);

    rotatePortrait.state =
        ESScreensaver_GetBoolSetting("settings.player.rotate_portrait", false);

    syphonOutput.state =
        ESScreensaver_GetBoolSetting("settings.player.syphon_output", false);
    // "Share video with" [Syphon]: the word is a link to Syphon's site, like
    // "Share video with Spout" on Windows. Clicking the checkbox's own text
    // still toggles it.
    syphonLink.bordered = NO;
    syphonLink.attributedTitle = [[NSAttributedString alloc]
        initWithString:@"Syphon"
            attributes:@{
                NSForegroundColorAttributeName : NSColor.linkColor,
                NSUnderlineStyleAttributeName : @(NSUnderlineStyleSingle),
                NSFontAttributeName : syphonOutput.font ?: [NSFont systemFontOfSize:0],
            }];
#ifndef SCREEN_SAVER
    [syphonOutput setHidden:NO];
    [syphonLink setHidden:NO];
#else
    [syphonOutput setHidden:YES];
    [syphonLink setHidden:YES];
#endif

    blackoutMonitors.state =
        ESScreensaver_GetBoolSetting("settings.player.blackout_monitors", true);

#ifdef SCREEN_SAVER
    [blackoutMonitors setHidden:true];
#endif

    useProxy.state =
        ESScreensaver_GetBoolSetting("settings.content.use_proxy", false);

    proxyHost.stringValue =
        (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
            "settings.content.proxy", "");

    m_origNickname =
        (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
            "settings.generator.nickname", "");

    emailTextField.stringValue = m_origNickname;

    digitCodeTextField.stringValue = @"";

    proxyLogin.stringValue =
        (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
            "settings.content.proxy_username", "");

    proxyPassword.stringValue =
        (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
            "settings.content.proxy_password", "");

    bool unlimited_cache =
        ESScreensaver_GetBoolSetting("settings.content.unlimited_cache", false);

    SInt32 cache_size =
        ESScreensaver_GetIntSetting("settings.content.cache_size", 10);

    if (cache_size == 0)
    {
        unlimited_cache = true;

        cache_size = 10;
    }

    [cacheTypeMatrix selectCellWithTag:(unlimited_cache ? 0 : 1)];
    cacheTypeMatrix.target = self;
    cacheTypeMatrix.action = @selector(cacheTypeChanged:);
    [self cacheTypeChanged:nil];

    cacheSizeField.intValue = cache_size;

    debugLog.state = ESScreensaver_GetBoolSetting("settings.app.log", false);
    serverField.stringValue = (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting("settings.content.server", ServerConfig::DEFAULT_DREAM_SERVER);

    contentFldr.stringValue =
        ((__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
             "settings.content.sheepdir", ""))
            .stringByAbbreviatingWithTildeInPath;

    version.stringValue = [NSString stringWithUTF8String:PlatformUtils::GetVersionLine().c_str()];

#ifndef DEBUG
    serverLabel.hidden = YES;
    serverField.hidden = YES;
#endif

    
    [self fixFlockSize];
    [self updateDiskErrors];
    
    installAndUpdateScreensaverButton.state = 
        ESScreensaver_GetBoolSetting("settings.app.auto_install_screensaver", false);
    keepScreensaverEnabledButton.state = 
        ESScreensaver_GetBoolSetting("settings.app.keep_screensaver_enabled", false);

    [self updateAuthUI];
    [self rememberSavedValues];
}

- (void)saveSettings
{
    double player_fps = playerFPS.doubleValue;

    if (player_fps < .1)
        player_fps = 20.0;

    ESScreensaver_SetDoubleSetting("settings.player.player_fps", player_fps);

    // Hardcode displaymode for now to Cubic as we have removed the setting
    ESScreensaver_SetIntSetting("settings.player.DisplayMode",2);

    ESScreensaver_SetBoolSetting("settings.player.vbl_sync",
                                 synchronizeVBL.state);

    ESScreensaver_SetBoolSetting("settings.player.preserve_AR",
                                 preserveAR.state);

    ESScreensaver_SetBoolSetting("settings.player.rotate_portrait",
                                 rotatePortrait.state);

    ESScreensaver_SetBoolSetting("settings.player.syphon_output",
                                 syphonOutput.state);

    ESScreensaver_SetBoolSetting("settings.player.blackout_monitors",
                                 blackoutMonitors.state);

    ESScreensaver_SetBoolSetting("settings.content.use_proxy", useProxy.state);

    ESScreensaver_SetStringSetting("settings.content.proxy",
                                   proxyHost.stringValue.UTF8String);

    ESScreensaver_SetStringSetting(
        "settings.content.sheepdir",
        contentFldr.stringValue.stringByStandardizingPath.UTF8String);

    ESScreensaver_SetStringSetting("settings.generator.nickname",
                                   emailTextField.stringValue.UTF8String);

    ESScreensaver_SetStringSetting("settings.content.proxy_username",
                                   proxyLogin.stringValue.UTF8String);

    ESScreensaver_SetStringSetting("settings.content.proxy_password",
                                   proxyPassword.stringValue.UTF8String);

    bool unlimited_cache = (cacheTypeMatrix.selectedCell.tag == 0);

    ESScreensaver_SetBoolSetting("settings.content.unlimited_cache",
                                 unlimited_cache);

    SInt32 cache_size = cacheSizeField.intValue;

    ESScreensaver_SetIntSetting("settings.content.cache_size", cache_size);

    // A limit of 0 reads back as unlimited: don't delete everything for it.
    if (!unlimited_cache && cache_size > 0) {
        std::uintmax_t cacheSize = (std::uintmax_t)cache_size * 1024 * 1024 * 1024;

        Cache::CacheManager& cm = Cache::CacheManager::getInstance();
        cm.resizeCache(cacheSize);
    }
    
    
    ESScreensaver_SetBoolSetting("settings.app.log", debugLog.state);

    ESScreensaver_SetStringSetting("settings.content.server", serverField.stringValue.UTF8String);
    
    ESScreensaver_SetBoolSetting("settings.app.auto_install_screensaver", installAndUpdateScreensaverButton.state);
    ESScreensaver_SetBoolSetting("settings.app.keep_screensaver_enabled", keepScreensaverEnabledButton.state);
    [self rememberSavedValues];
}

- (IBAction)openSyphonSite:(id)__unused sender
{
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://syphon.info/"]];
}

// MARK: Create Account
- (IBAction)goToCreateAccountPage:(id)__unused sender
{
#ifdef STAGE
    NSURL* helpURL = [NSURL URLWithString:@"https://stage.infinidream.ai/account"];
#else
    NSURL* helpURL = [NSURL URLWithString:@"https://alpha.infinidream.ai/account"];
#endif
    [[NSWorkspace sharedWorkspace] openURL:helpURL];
}

/*- (IBAction)goToLearnMorePage:(id)__unused sender
{
    NSURL* helpURL = [NSURL URLWithString:@"https://infinidream.ai/learnmore"];

    [[NSWorkspace sharedWorkspace] openURL:helpURL];
}*/

- (IBAction)chooseContentFolder:(id)__unused sender
{
    NSTextField* field = nil;

    field = contentFldr;

    if (field)
    {
        NSOpenPanel* openPanel = [NSOpenPanel openPanel];
        NSInteger result = NSOKButton;
        NSString* path = field.stringValue.stringByExpandingTildeInPath;

        [openPanel setCanChooseFiles:NO];
        [openPanel setCanChooseDirectories:YES];
        [openPanel setCanCreateDirectories:YES];
        [openPanel setAllowsMultipleSelection:NO];
        // Open on the folder that holds the content folder, where a new one would go
        // (#603).
        NSString* container = path.stringByStandardizingPath.stringByDeletingLastPathComponent;
        openPanel.directoryURL =
            [NSURL fileURLWithPath:(container.length ? container : path.stringByStandardizingPath)
                       isDirectory:YES];

        result = [openPanel runModal];
        // URL is the folder chosen; directoryURL is only the one the panel was showing,
        // which, opened on the parent, is the folder above the one picked (#603).
        if (result == NSOKButton && openPanel.URL)
        {
            field.objectValue =
                openPanel.URL.path.stringByAbbreviatingWithTildeInPath;
        }
    }

    [self fixFlockSize];
    [self updateDiskErrors];
    [self updateOKButton];
}

- (IBAction)restartLogin:(id)__unused sender
{
    // Restart validation
    m_loginWasSuccessful = false;
    m_sentCode = false;
    digitCodeTextField.stringValue = @"";
    [self updateAuthUI];
}

// MARK: Validate login
- (IBAction)validateLogin:(id)__unused sender
{
    if (EDreamClient::IsLoggedIn())
    {
        // Store the current email before signing out
        m_previousLoginEmail = [emailTextField.stringValue copy];
        
        EDreamClient::SignOut();

        m_sentCode = false;
        digitCodeTextField.stringValue = @"";
        [self updateAuthUI];
    }
    else
    {
        if (!m_sentCode) {
            // Also trim the email address just in case here, AppKit is unpredictible
             NSString *trimmedEmail = [emailTextField.stringValue stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
 

            // Save email
            ESScreensaver_SetStringSetting("settings.generator.nickname",
                                           trimmedEmail.UTF8String);
            
            // Make sure we save that locally
            m_origNickname = trimmedEmail;
            
            // Update the text field with the trimmed value for consistency
            emailTextField.stringValue = trimmedEmail;

            // Ask for the code to be sent
            auto result = EDreamClient::SendCode();

            if (result.success) {
                m_sentCode = true;
                //loginTestStatusText.stringValue = @(result.message.c_str());
                [self updateAuthUI];
            } else {
                m_sentCode = false;
                loginStatusImage.image = redImage;
                // Keep email field enabled and reset the UI state
                [emailTextField setEnabled:YES];
                [digitCodeTextField setEnabled:NO];
                MagicLink_ShowSendFailureAlert(self.window, result);
                [self updateAuthUI];
            }
        } else {
            if (digitCodeTextField.stringValue.length != 6) {
                return;
            }

            // Try validating code
            EDreamClient::ValidateCodeResult validateResult =
                EDreamClient::ValidateCodeDetailed(digitCodeTextField.stringValue.UTF8String);
            if (validateResult.success) {
                // Login successful
                m_sentCode = false;
                m_loginWasSuccessful = true;
                
                // Check if the email has changed from the previous login
                if (m_previousLoginEmail && ![m_previousLoginEmail isEqualToString:emailTextField.stringValue]) {

                    [self showRestartMessageAndRelaunch];
                }
                
                
                EDreamClient::DidSignIn(); // Let client know we signed in
                
                [self updateAuthUI];
            } else {
                // Code validation failed
                m_loginWasSuccessful = false;
                MagicLink_ShowValidateFailureAlert(self.window, validateResult);
                [self updateAuthUI];
            }
        }
    }
}

- (IBAction)goToHelpPage:(id)__unused sender
{
#ifdef STAGE
    NSURL* helpURL = [NSURL URLWithString:@"https://stage.infinidream.ai/help"];
#else
    NSURL* helpURL = [NSURL URLWithString:@"https://alpha.infinidream.ai/help"];
#endif

    [[NSWorkspace sharedWorkspace] openURL:helpURL];
}

- (IBAction)openRemoteControl:(id)__unused sender
{
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/rc"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/rc"]];
#endif
}

- (IBAction)openBrowsePlaylist:(id)__unused sender
{
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/playlists"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/playlists"]];
#endif
}

#pragma mark - NSTextFieldDelegate

- (void)controlTextDidChange:(NSNotification *)notification
{
    if (notification.object != digitCodeTextField) {
        return;
    }

    NSString *text = digitCodeTextField.stringValue;

    // Remove non-digits
    NSString *numbersOnly = [text stringByReplacingOccurrencesOfString:@"[^0-9]"
                                                            withString:@""
                                                               options:NSRegularExpressionSearch
                                                                 range:NSMakeRange(0, text.length)];

    // Limit to 6 digits
    if (numbersOnly.length > 6) {
        numbersOnly = [numbersOnly substringToIndex:6];
    }

    // Update field if changed
    if (![text isEqualToString:numbersOnly]) {
        digitCodeTextField.stringValue = numbersOnly;
    }

    // Only allow validating once a full 6-digit code is entered
    if (m_sentCode && !EDreamClient::IsLoggedIn()) {
        [signInButton setEnabled:(numbersOnly.length == 6)];
    }
}

- (void)dealloc
{
    if (m_escapeMonitor)
        [NSEvent removeMonitor:m_escapeMonitor];
    if (m_textChangeObserver)
        [NSNotificationCenter.defaultCenter removeObserver:m_textChangeObserver];
    [emailTextField setDelegate:nil];
    [digitCodeTextField setDelegate:nil];
}

- (void)showRestartMessageAndRelaunch
{
    NSAlert *alert = [[NSAlert alloc] init];
    [alert setMessageText:@"Account Change Detected"];
    [alert setInformativeText:@"infinidream will now exit. Please restart the application to take your new settings into account."];
    [alert addButtonWithTitle:@"OK"];
    
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse returnCode) {
        if (returnCode == NSAlertFirstButtonReturn) {
            // Defer exit to the next run loop so the sheet can fully dismiss (avoids hang).
            dispatch_async(dispatch_get_main_queue(), ^{
                exit(0);
            });
        }
    }];
}

- (void)relaunchApplication
{
    std::exit(0);
    
    NSString *appPath = [NSString stringWithUTF8String:PlatformUtils::GetAppPath().c_str()];
    NSURL *appURL = [NSURL fileURLWithPath:appPath];
    
    NSWorkspace *workspace = [NSWorkspace sharedWorkspace];
    NSError *error = nil;
    
    // Launch the new instance
    [workspace openApplicationAtURL:appURL
                      configuration:[NSWorkspaceOpenConfiguration configuration]
              completionHandler:^(NSRunningApplication * _Nullable app, NSError * _Nullable error) {
                  if (app) {
                      // The new instance was launched successfully, now we can exit the current instance
                      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
                          std::exit(0);
                      });
                  } else {
                      // If the launch failed, log an error and don't exit
                      g_Log->Error("Failed to relaunch the application. Error: %s", error.localizedDescription.UTF8String);
                  }
              }];
}

@end
