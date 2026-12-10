#import "ESConfiguration.h"
#import "ESScreensaver.h"
#ifndef SCREEN_SAVER
#import "ESScreensaverView.h"
#endif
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
#include "ContentFolderChange.h"

#include <atomic>
#include <memory>

// Opens the first-run wizard while signed out (client.h; ESWindow registers the Mac side).
extern void ESShowFirstTimeSetup();

#include "MagicLinkAuthAlertsApple.inl"
#include "KeysHelpApple.inl"

namespace CFC = ContentFolderChange;

// The content folder move under way, if any (one settings window at a time).
static CFC::Move g_contentMove;

//using namespace ContentDownloader;

@interface ESConfiguration () <NSTextFieldDelegate>
{
    id m_escapeMonitor;
    BOOL m_authBusy; // the sign-out request is running off the main thread
    id m_textChangeObserver;
    NSArray* m_savedValues;  // the settings as loaded or saved: OK is on when they differ
    void (^m_cancelMove)(void);  // the Cancel button of a content folder move
    // The Account box's two rows (see -layOutAccountBox): the status line and the buttons.
    NSStackView* m_accountTopRow;
    NSStackView* m_accountBottomRow;
    NSButton* m_manageAccountButton;  // signed in: beside Sign out, opens the account page
}
@end

@implementation ESConfiguration

- (IBAction)ok:(id)__unused sender
{
    if (!okButton.isEnabled)
        return;
    // Not while a sign-in request runs: its reply shows its result, or an alert, on this
    // sheet, which would be gone (code review M10).
    if (m_checkingLogin || m_confirming || m_authBusy)
        return;

    // Nothing changed: OK just closes, as Cancel does.
    if (m_savedValues && [[self editableValues] isEqualToArray:m_savedValues])
    {
        [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
        return;
    }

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

static NSString* PathString(const std::filesystem::path& path)
{
    return [NSString stringWithUTF8String:path.string().c_str()];
}

// An alert's text as paragraphs, each a sentence and, under it, a folder on its own line.
// A path inside NSAlert's text wraps at any slash and can run to several lines; here it
// takes one line, shortened in the middle as Finder does, and hovering shows all of it.
// Each paragraph is @[sentence, path], with @"" for no path.
static void SetAlertParagraphs(NSAlert* alert, NSArray<NSArray<NSString*>*>* paragraphs)
{
    const CGFloat width = 320;
    NSFont* font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    NSStackView* stack = [[NSStackView alloc] init];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 2;
    for (NSArray<NSString*>* paragraph : paragraphs)
    {
        NSTextField* sentence = [NSTextField wrappingLabelWithString:paragraph[0]];
        sentence.font = font;
        sentence.preferredMaxLayoutWidth = width;
        [sentence.widthAnchor constraintEqualToConstant:width].active = YES;
        [stack addArrangedSubview:sentence];
        NSView* last = sentence;
        if (paragraph.count > 1 && paragraph[1].length)
        {
            NSTextField* path = [NSTextField labelWithString:paragraph[1]];
            path.font = font;
            path.lineBreakMode = NSLineBreakByTruncatingMiddle;
            path.selectable = YES;
            path.toolTip = paragraph[1];
            [path setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                           forOrientation:NSLayoutConstraintOrientationHorizontal];
            [path.widthAnchor constraintLessThanOrEqualToConstant:width - 12].active = YES;
            // Indented under its sentence.
            NSStackView* indent = [NSStackView stackViewWithViews:@[ path ]];
            indent.edgeInsets = NSEdgeInsetsMake(0, 12, 0, 0);
            [stack addArrangedSubview:indent];
            last = indent;
        }
        [stack setCustomSpacing:10 afterView:last];
    }
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    NSView* container = [[NSView alloc] init];
    [container addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:container.leadingAnchor],
        [stack.topAnchor constraintEqualToAnchor:container.topAnchor],
        [stack.widthAnchor constraintEqualToConstant:width],
    ]];
    [container layoutSubtreeIfNeeded];
    const NSSize size = stack.fittingSize;
    container.frame = NSMakeRect(0, 0, width, size.height);
    alert.informativeText = @"";
    alert.accessoryView = container;
}

// A shared question's paragraphs (ContentFolderChange), for SetAlertParagraphs: folders
// shortened with ~, and the button names in typographic quotes.
static NSArray<NSArray<NSString*>*>* AlertParagraphs(const std::vector<CFC::Paragraph>& paragraphs)
{
    NSMutableArray* result = [NSMutableArray array];
    for (const auto& paragraph : paragraphs)
    {
        NSString* text = [NSString stringWithUTF8String:paragraph.text.c_str()];
        text = [text stringByReplacingOccurrencesOfString:@"\"Move\"" withString:@"\u201CMove\u201D"];
        text = [text stringByReplacingOccurrencesOfString:@"\"Use As Is\""
                                               withString:@"\u201CUse As Is\u201D"];
        [result addObject:@[
            text,
            paragraph.path.empty() ? @"" : PathString(paragraph.path).stringByAbbreviatingWithTildeInPath,
        ]];
    }
    return result;
}

// A shared question as an alert: its title and paragraphs, no buttons yet.
static NSAlert* AlertFor(const CFC::Question& question)
{
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = [NSString stringWithUTF8String:question.title.c_str()];
    SetAlertParagraphs(alert, AlertParagraphs(question.paragraphs));
    return alert;
}

// The folder infinidream uses when none is chosen, or nil before the settings storage is
// up (Root() is "?" until then).
static NSString* DefaultContentFolder()
{
    if (g_Settings()->Root() == "?")
        return nil;
    return PathString(Cache::PathManager::defaultRootPath()).stringByStandardizingPath;
}

// The saved content folder. None chosen ("") means the default folder.
static NSString* StoredContentFolder()
{
    NSString* stored = ((__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
                            "settings.content.sheepdir", ""))
                           .stringByStandardizingPath;
    if (stored.length == 0)
        if (NSString* folder = DefaultContentFolder())
            return folder;
    return stored;
}

- (void)setRedText:(NSTextField*)field to:(const std::string&)text
{
    field.stringValue = [NSString stringWithUTF8String:text.c_str()];
    field.hidden = text.empty();
    // Room for two or three lines: anything longer ends in "…", and hovering shows all of it.
    field.cell.truncatesLastVisibleLine = YES;
    field.toolTip = text.empty() ? nil : field.stringValue;
}

// The red lines: a disk problem the downloader found, and a problem with the content
// folder, either the one in use or the one just chosen.
- (void)updateDiskErrors
{
    // PathManager reads its folder once: not before the settings storage is up, or it
    // would keep a wrong one. (Root() is "?" until then.)
    if (g_Settings()->Root() == "?")
        return;

    NSString* chosenString = contentFldr.stringValue.stringByStandardizingPath;
    const bool edited = chosenString.length && ![chosenString isEqualToString:StoredContentFolder()];
    const CFC::DiskErrors errors = CFC::CurrentDiskErrors(PathFromField(contentFldr), edited);
    const std::string& diskError = errors.disk;
    const std::string& folderError = errors.folder;

    [self setRedText:diskErrorText to:diskError];
    [self setRedText:contentFolderErrorText to:folderError];
}

// A lower storage limit deletes the oldest dreams when saved: ask first.
- (void)confirmStorageLimitThen:(void (^)(void))next
{
    const bool unlimited = (cacheTypeMatrix.selectedCell.tag == 0);
    const int newLimitGB = cacheSizeField.intValue;
    const CFC::Question question = CFC::AskAboutStorageLimit(unlimited, newLimitGB);
    if (question.ask == CFC::Ask::None)
    {
        next();
        return;
    }

    NSAlert* alert = AlertFor(question);
    alert.alertStyle = NSAlertStyleWarning;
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

// A question with only OK: a folder that can't be used, or a move that failed.
- (void)showContentFolderError:(const CFC::Question&)question
{
    NSAlert* alert = AlertFor(question);
    alert.alertStyle = NSAlertStyleWarning;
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
    const CFC::Question question = CFC::AskAboutFolder(to, [self formStorageLimitBytes]);
    switch (question.ask)
    {
    case CFC::Ask::Switch:
    {
        NSAlert* alert = AlertFor(question);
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
    case CFC::Ask::Move:
    {
        NSAlert* alert = AlertFor(question);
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
        return;
    }
    case CFC::Ask::None:
        // The folder in use (the default one, when the chosen one went missing): nothing
        // to move, and no restart needed.
        next();
        return;
    default:
        [self showContentFolderError:question];
        m_confirming = NO;
        return;
    }
}

// The storage limit the form will save, in bytes; 0 for unlimited.
- (std::uintmax_t)formStorageLimitBytes
{
    return CFC::StorageLimitBytes(cacheTypeMatrix.selectedCell.tag == 0, cacheSizeField.intValue);
}

// Moves the dreams on a background thread (ContentFolderChange's Move) behind a progress
// sheet; on success saves the settings and restarts, otherwise says why and leaves
// everything as it was. The player keeps its clips: the Mac can move open files.
- (void)moveContentFrom:(std::filesystem::path)from to:(std::filesystem::path)to
{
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
    cancel.target = self;
    cancel.action = @selector(cancelContentMove:);
    m_cancelMove = ^{
        g_contentMove.Cancel();
        label.stringValue = @"Cancelling…";
        cancel.enabled = NO;
    };
    [panel.contentView addSubview:label];
    [panel.contentView addSubview:bar];
    [panel.contentView addSubview:cancel];
    [self.window beginSheet:panel completionHandler:nil];

    g_contentMove.Start(from, to, [self formStorageLimitBytes]);

    // Progress, and the end of the move, as the ImGui dialogs poll them each frame.
    [NSTimer scheduledTimerWithTimeInterval:0.1
                                    repeats:YES
                                      block:^(NSTimer* timer) {
        if (!g_contentMove.Cancelling() && g_contentMove.Total())
        {
            bar.indeterminate = NO;
            bar.doubleValue = g_contentMove.Fraction();
            label.stringValue = [NSString
                stringWithFormat:@"Moving dreams… %@ of %@", FormatBytes(g_contentMove.Done()),
                                 FormatBytes(g_contentMove.Total())];
        }
        if (!g_contentMove.Finished())
            return;
        [timer invalidate];
        self->m_cancelMove = nil;
        [self.window endSheet:panel];
        [panel orderOut:nil];
        CFC::Question error;
        if (g_contentMove.Finish(error))
        {
            [self saveAndRestart];
            return;
        }
        self->m_confirming = NO;
        if (error.ask != CFC::Ask::None)
            [self showContentFolderError:error];
    }];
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
    g_Log->Info("Content folder changed; restarting");

#ifdef SCREEN_SAVER
    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"The screensaver will restart";
    alert.informativeText = @"It restarts to use the new storage location.";
    [alert addButtonWithTitle:@"OK"];
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse) {
        dispatch_async(dispatch_get_main_queue(), ^{
            exit(0);
        });
    }];
#else
    [self relaunch];
#endif
}

#ifndef SCREEN_SAVER
// Opens the app again once this copy has quit and let go of its instance lock, then quits.
- (void)relaunch
{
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
}
#endif

// Closes without saving. The dialog reloads the saved settings when it opens again.
- (IBAction)cancel:(id)__unused sender
{
    // Escape comes here too. Not while a sign-in request runs, as in ok:.
    if (!cancelButton.isEnabled || m_confirming || m_authBusy)
        return;
    [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
}

// MARK: OK only when something changed

// Every value OK saves, except the email, which signing in saves itself.
- (NSArray*)editableValues
{
    return @[
        @(preserveAR.state), @(rotatePortrait.state), @(syphonOutput.state),
        contentFldr.stringValue.stringByStandardizingPath,
        @(cacheTypeMatrix.selectedCell.tag), @(cacheSizeField.intValue),
        @(installAndUpdateScreensaverButton.state),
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
    // Always on, as on Windows and Linux: -ok: saves when something changed and
    // otherwise just closes. Blue (Return) once signed in; see -updateAuthUI.
    okButton.enabled = YES;

    // Use Default is off when the field already shows the default folder.
    NSString* defaultFolder = DefaultContentFolder();
    useDefaultContentFolderButton.enabled =
        defaultFolder &&
        !(contentFldr.stringValue.length &&
          Cache::PathManager::sameFolder(PathFromField(contentFldr), defaultFolder.UTF8String));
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

// Controls tab, left column: what the arrow keys and the A and D keys do, the text flowing
// around a picture for each, then where to find the other keys. A text view, because a label can't wrap around anything.
- (void)buildKeysHelp
{
    KeysHelp_Build(controlsKeysView, [NSBundle bundleForClass:[self class]], 12);
    ControlsHelp_SetTexts(controlsPlaylistText, controlsPlaylistButton, controlsRemoteText,
                          controlsRemoteButton);
}

- (void)awakeFromNib // was - (NSWindow *)window
{
    [self buildKeysHelp];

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
    emailTextField.delegate = self;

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

    [self layOutAccountBox];

    // We initially load the settings here, this avoid flickering of the ui
    [self loadSettings];
}

// The Account box holds two rows, with equal space above, between and below them, each row's
// items spread evenly across it (-setAccountRow:items:). Signed in: the status line, then
// Sign out. Signed out: the status line and Sign in, then the signup link. Built here rather
// than in the xib, whose constraints tie these to the old sign-in form; that form never shows
// (the wizard is the one place to sign in), so its fields come out.
- (void)layOutAccountBox
{
    NSView* box = signInButton.superview;
    if (!box || m_accountTopRow)
        return;
    for (NSView* view in @[ emailTextField, emailLabel, digitCodeLabel ])
        [view removeFromSuperview];
    [retryLoginButton removeFromSuperview];
    [digitCodeTextField removeFromSuperview];
    // Their outlets are strong, so they live on outside the box, out of both rows.
    for (NSView* view in @[ loginStatusImage, loginTestStatusText, signInButton, createAccountButton ])
        [view removeFromSuperview];
    // The xib made the signup link a recessed button, switched on: a toolbar style whose bezel
    // shows only under the mouse, and whose title didn't show either. A plain push button, as
    // Sign in and Sign out are.
    [createAccountButton setButtonType:NSButtonTypeMomentaryPushIn];
    createAccountButton.bezelStyle = NSBezelStylePush;
    createAccountButton.state = NSControlStateValueOff;
    createAccountButton.showsBorderOnlyWhileMouseInside = NO;

    m_manageAccountButton = [NSButton buttonWithTitle:@"Manage Account"
                                               target:self
                                               action:@selector(goToMyAccountPage:)];
    m_manageAccountButton.bezelStyle = NSBezelStylePush;
    m_manageAccountButton.controlSize = signInButton.controlSize;
    m_manageAccountButton.font = signInButton.font;

    // The status text sizes to its words, so the status line can be centered.
    [loginTestStatusText removeConstraints:loginTestStatusText.constraints];
    loginTestStatusText.lineBreakMode = NSLineBreakByTruncatingTail;
    [loginTestStatusText setContentHuggingPriority:NSLayoutPriorityDefaultHigh
                                    forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView* status = [NSStackView stackViewWithViews:@[ loginStatusImage, loginTestStatusText ]];
    status.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    status.alignment = NSLayoutAttributeCenterY;
    status.spacing = 8;
    m_accountTopRow = [NSStackView stackViewWithViews:@[ status ]];
    m_accountBottomRow = [NSStackView stackViewWithViews:@[]];

    // Spacers above, between and below the rows, all the same height.
    NSMutableArray<NSView*>* column = [NSMutableArray array];
    NSMutableArray<NSView*>* spacers = [NSMutableArray array];
    for (NSView* row in @[ m_accountTopRow, m_accountBottomRow ])
    {
        NSView* spacer = [[NSView alloc] init];
        [spacers addObject:spacer];
        [column addObject:spacer];
        [column addObject:row];
    }
    [spacers addObject:[[NSView alloc] init]];
    [column addObject:spacers.lastObject];
    NSStackView* stack = [NSStackView stackViewWithViews:column];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeCenterX;
    stack.distribution = NSStackViewDistributionFill;
    stack.spacing = 0;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [box addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:box.leadingAnchor],
        [stack.trailingAnchor constraintEqualToAnchor:box.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:box.topAnchor],
        [stack.bottomAnchor constraintEqualToAnchor:box.bottomAnchor],
        [m_accountTopRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
        [m_accountBottomRow.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
        [spacers[1].heightAnchor constraintEqualToAnchor:spacers[0].heightAnchor],
        [spacers[2].heightAnchor constraintEqualToAnchor:spacers[0].heightAnchor],
    ]];
}

// Puts items in a row, spread evenly: equal space before, between and after them.
- (void)setAccountRow:(NSStackView*)row items:(NSArray<NSView*>*)items
{
    for (NSView* view in row.arrangedSubviews.copy)
    {
        [row removeArrangedSubview:view];
        [view removeFromSuperview];
    }
    row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row.alignment = NSLayoutAttributeCenterY;
    row.distribution = NSStackViewDistributionFill;
    row.spacing = 0;
    NSMutableArray<NSView*>* spacers = [NSMutableArray array];
    for (NSView* item in items)
    {
        NSView* spacer = [[NSView alloc] init];
        [spacers addObject:spacer];
        [row addArrangedSubview:spacer];
        [row addArrangedSubview:item];
    }
    [spacers addObject:[[NSView alloc] init]];
    [row addArrangedSubview:spacers.lastObject];
    for (NSUInteger i = 1; i < spacers.count; ++i)
        [spacers[i].widthAnchor constraintEqualToAnchor:spacers[0].widthAnchor].active = YES;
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
#ifdef SCREEN_SAVER
    [self updateAuthUI:@"Not signed in. Open infinidream to sign in."];
#else
    [self updateAuthUI:@"Not signed in."];
#endif
}

- (void)updateAuthUI:(NSString*)failMessage
{
    // Hidden, the heading still holds its place, so the box under it doesn't move.
    signInHeading.hidden = EDreamClient::IsLoggedIn();
    NSView* status = loginStatusImage.superview;

    if (EDreamClient::IsLoggedIn())
    {
        loginStatusImage.image = self->greenImage;
        loginTestStatusText.stringValue =
            [NSString stringWithFormat:@"Signed in as %@", m_origNickname];
        m_loginWasSuccessful = YES;
        signInButton.title = @"Sign out";
        [signInButton setEnabled:true];

        [signInButton setHidden:NO];
        [createAccountButton setHidden:YES];
        [tabView setHidden:NO];
        // The status line, then Manage Account and Sign out under it.
        if (status && m_accountTopRow)
        {
            [self setAccountRow:m_accountTopRow items:@[ status ]];
            [self setAccountRow:m_accountBottomRow items:@[ m_manageAccountButton, signInButton ]];
        }
    }
    else
    {
        // The wizard is the one place to sign in: Sign in closes the settings and opens it.
        // The screensaver has no wizard, so it only says to open the app.
        loginStatusImage.image = self->redImage;
        loginTestStatusText.stringValue = failMessage;
        m_loginWasSuccessful = NO;
        signInButton.title = @"Sign in\u2026";
        // The status line and Sign in side by side, then the signup link under them.
#ifdef SCREEN_SAVER
        [signInButton setHidden:YES];
        NSArray<NSView*>* top = status ? @[ status ] : @[];
#else
        [signInButton setHidden:NO];
        [signInButton setEnabled:YES];
        NSArray<NSView*>* top = status ? @[ status, signInButton ] : @[];
#endif
        [createAccountButton setHidden:NO];
        [tabView setHidden:YES];
        if (status && m_accountTopRow)
        {
            [self setAccountRow:m_accountTopRow items:top];
            [self setAccountRow:m_accountBottomRow items:@[ createAccountButton ]];
        }
    }

    [self updateDefaultButton];
}

// Return goes to the default (blue) button: OK once signed in, otherwise Sign in. Escape
// cancels via the monitor in awakeFromNib.
- (void)updateDefaultButton
{
    BOOL okIsDefault = EDreamClient::IsLoggedIn();
    okButton.keyEquivalent = okIsDefault ? @"\r" : @"";
    signInButton.keyEquivalent = okIsDefault ? @"" : @"\r";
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

    m_origNickname =
        (__bridge_transfer NSString*)ESScreensaver_CopyGetStringSetting(
            "settings.generator.nickname", "");

    emailTextField.stringValue = m_origNickname;

    digitCodeTextField.stringValue = @"";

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


    contentFldr.stringValue = StoredContentFolder().stringByAbbreviatingWithTildeInPath;

    version.stringValue = [NSString stringWithUTF8String:PlatformUtils::GetVersionLine().c_str()];


    
    [self fixFlockSize];
    [self updateDiskErrors];
    
    installAndUpdateScreensaverButton.state = 
        ESScreensaver_GetBoolSetting("settings.app.auto_install_screensaver", true);
    keepScreensaverEnabledButton.state = 
        ESScreensaver_GetBoolSetting("settings.app.keep_screensaver_enabled", true);

    [self updateAuthUI];
    [self rememberSavedValues];
}

- (void)saveSettings
{
    // Hardcode displaymode for now to Cubic as we have removed the setting
    ESScreensaver_SetIntSetting("settings.player.DisplayMode",2);

    ESScreensaver_SetBoolSetting("settings.player.preserve_AR",
                                 preserveAR.state);

    ESScreensaver_SetBoolSetting("settings.player.rotate_portrait",
                                 rotatePortrait.state);

    ESScreensaver_SetBoolSetting("settings.player.syphon_output",
                                 syphonOutput.state);

    // The default folder is saved as none chosen, so it keeps following the default.
    NSString* contentFolder = contentFldr.stringValue.stringByStandardizingPath;
    NSString* defaultFolder = DefaultContentFolder();
    if (defaultFolder && contentFolder.length &&
        Cache::PathManager::sameFolder(PathFromField(contentFldr), defaultFolder.UTF8String))
        contentFolder = @"";
    ESScreensaver_SetStringSetting("settings.content.sheepdir", contentFolder.UTF8String);

    ESScreensaver_SetStringSetting("settings.generator.nickname",
                                   emailTextField.stringValue.UTF8String);

    bool unlimited_cache = (cacheTypeMatrix.selectedCell.tag == 0);

    ESScreensaver_SetBoolSetting("settings.content.unlimited_cache",
                                 unlimited_cache);

    SInt32 cache_size = cacheSizeField.intValue;

    ESScreensaver_SetIntSetting("settings.content.cache_size", cache_size);

    // A limit of 0 reads back as unlimited: don't delete everything for it. When the
    // content folder changes, the app restarts next: a move already applied the limit and
    // emptied the old folder, and "Use As Is" leaves the old folder's dreams alone.
    const std::filesystem::path chosenFolder = PathFromField(contentFldr);
    const bool folderChanges =
        !chosenFolder.empty() &&
        !Cache::PathManager::sameFolder(chosenFolder,
                                        Cache::PathManager::getInstance().rootPath());
    if (!unlimited_cache && cache_size > 0 && !folderChanges) {
        std::uintmax_t cacheSize = (std::uintmax_t)cache_size * 1024 * 1024 * 1024;

        Cache::CacheManager& cm = Cache::CacheManager::getInstance();
        cm.resizeCache(cacheSize);
    }
    
    

    
    ESScreensaver_SetBoolSetting("settings.app.auto_install_screensaver", installAndUpdateScreensaverButton.state);
    const bool keptScreensaverEnabled =
        ESScreensaver_GetBoolSetting("settings.app.keep_screensaver_enabled", true);
    ESScreensaver_SetBoolSetting("settings.app.keep_screensaver_enabled", keepScreensaverEnabledButton.state);
#ifndef SCREEN_SAVER
    // Turning it on takes effect now, not at the next app start (#892). Turning it off
    // leaves the system screensaver as it is: the app just stops reasserting it.
    if (keepScreensaverEnabledButton.state == NSControlStateValueOn && !keptScreensaverEnabled)
        [[ScreensaverInstaller sharedInstaller] enableScreensaverIfNeeded];
#endif
    // Set*Setting only changes the settings in memory: write them now, not at the next
    // commit from elsewhere or at quit, so a crash doesn't lose them (#941).
    g_Settings()->Storage()->Commit();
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

// The account page on the website, for a signed-in user (/account is the sign-up page).
- (IBAction)goToMyAccountPage:(id)__unused sender
{
#ifdef STAGE
    NSURL* url = [NSURL URLWithString:@"https://stage.infinidream.ai/my-profile"];
#else
    NSURL* url = [NSURL URLWithString:@"https://alpha.infinidream.ai/my-profile"];
#endif
    [[NSWorkspace sharedWorkspace] openURL:url];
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

// Back to the folder in the data folder that infinidream uses when none is chosen. OK
// then moves the dreams back, or not, as for any other folder.
- (IBAction)useDefaultContentFolder:(id)__unused sender
{
    NSString* folder = DefaultContentFolder();
    if (!folder)
        return;
    // It may not exist, e.g. on a new install that chose another folder from the start.
    std::error_code ec;
    std::filesystem::create_directories(folder.UTF8String, ec);
    contentFldr.stringValue = folder.stringByAbbreviatingWithTildeInPath;
    [self fixFlockSize];
    [self updateDiskErrors];
    [self updateOKButton];
}

// MARK: Validate login

// Runs a sign-in or sign-out request off the main thread, then `done` back on it. On the
// Mac the main thread is the render thread, and a network request there stops drawing
// until it finishes (#913): Debug builds assert on it. The sign-in controls are off
// meanwhile; `done` turns them back on through -updateAuthUI.
- (void)runAuthRequest:(void (^)(void))request then:(void (^)(void))done
{
    m_authBusy = YES;
    [signInButton setEnabled:NO];
    [retryLoginButton setEnabled:NO];
    [emailTextField setEnabled:NO];
    [digitCodeTextField setEnabled:NO];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        request();
        dispatch_async(dispatch_get_main_queue(), ^{
            self->m_authBusy = NO;
            done();
        });
    });
}

// The account button: Sign out once signed in, Sign in otherwise (the xib still calls it
// validateLogin:). Sign out asks first, signs out (which closes the socket), then closes the
// settings and opens the wizard to sign in again; Sign in opens the wizard straight away. No
// restart: the wizard can sign in to any account in place. The screensaver has no wizard: it
// only signs out.
- (IBAction)validateLogin:(id)__unused sender
{
    if (m_authBusy)
        return;

    if (!EDreamClient::IsLoggedIn())
    {
#ifndef SCREEN_SAVER
        [self closeAndOpenWizard];
#endif
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = @"Sign out?";
#ifdef SCREEN_SAVER
    alert.informativeText = @"Open infinidream to sign in again.";
#else
    alert.informativeText = @"You'll need an account and a 6-digit code from your email to "
                             "sign in again. The settings will close and the sign-in window "
                             "will open.";
#endif
    [alert addButtonWithTitle:@"Sign Out"];
    [alert addButtonWithTitle:@"Cancel"];
    m_confirming = YES;
    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse response) {
        self->m_confirming = NO;
        if (response != NSAlertFirstButtonReturn)
            return;
        [self runAuthRequest:^{
            EDreamClient::SignOut();
        } then:^{
            g_Log->Info("Signed out");
#ifndef SCREEN_SAVER
            [self closeAndOpenWizard];
#else
            [self updateAuthUI];
#endif
        }];
    }];
}

#ifndef SCREEN_SAVER
// Closes the settings, then opens the wizard over the same window, as at startup when signed
// out. On the next turn of the run loop, once the settings sheet has gone.
- (void)closeAndOpenWizard
{
    g_Log->Info("Closing the settings to sign in");
    [NSApp endSheet:self.window returnCode:m_loginWasSuccessful];
    dispatch_async(dispatch_get_main_queue(), ^{
        ESShowFirstTimeSetup();
    });
}
#endif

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

- (void)dealloc
{
    if (m_escapeMonitor)
        [NSEvent removeMonitor:m_escapeMonitor];
    if (m_textChangeObserver)
        [NSNotificationCenter.defaultCenter removeObserver:m_textChangeObserver];
    [emailTextField setDelegate:nil];
    [digitCodeTextField setDelegate:nil];
}

@end
