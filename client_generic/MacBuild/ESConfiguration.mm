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

#include "MagicLinkAuthAlertsApple.inl"

namespace CFC = ContentFolderChange;

// The content folder move under way, if any (one settings window at a time).
static CFC::Move g_contentMove;

//using namespace ContentDownloader;

@interface ESConfiguration () <NSTextFieldDelegate>
{
    id m_escapeMonitor;
    // Just signed out, and nothing typed since: OK is the blue button, since a sign-out
    // can't be cancelled. Typing an email hands Return back to Send code.
    BOOL m_justSignedOut;
    BOOL m_authBusy; // a sign-in or sign-out request is running off the main thread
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
    // Room for two lines: anything longer ends in "…", and hovering shows all of it.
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
    if (!controlsKeysView || controlsKeysView.subviews.count)
        return;

    static const CGFloat kInset = 8, kGap = 8;
    static const NSSize kArrowsSize = {84, 84}, kSpeedSize = {96, 48};
    NSString* heading = @"Keyboard commands:";
    NSString* arrows = @"Use the left and right arrow keys to navigate the playlist.";
    NSString* likes = @"Use the up arrow key to like a dream, and the down arrow key to dislike "
                      @"and delete a dream, and never see it again.";
    NSString* learns = @"Infinidream learns from you and from everyone to generate better dreams.";
    NSString* speed = @"Use the A and D keys to adjust the speed of playback.";
    NSString* more = @"Press F1 to see more keyboard controls.";

    // Placed so its first line and left edge match the label in the right column.
    // The column is not flipped: y is the gap under the text, and the height sets the top.
    NSRect frame = NSInsetRect(controlsKeysView.bounds, kInset, 0);
    frame.origin.y = 2;
    frame.size.height -= 2 + kInset + 4;
    NSTextView* text = [[NSTextView alloc] initWithFrame:frame];
    text.verticallyResizable = NO; // or text that doesn't fit would push the top up
    text.editable = NO;
    text.selectable = NO;
    text.drawsBackground = NO;
    text.textContainerInset = NSZeroSize;
    text.textContainer.lineFragmentPadding = 0;

    NSMutableParagraphStyle* style = [[NSMutableParagraphStyle alloc] init];
    // Not justified as the right column's labels are: the short lines beside a picture
    // would stretch into wide gaps.
    style.alignment = NSTextAlignmentLeft;
    style.paragraphSpacing = 10;
    [text.textStorage setAttributedString:
        [[NSAttributedString alloc]
            initWithString:[@[ heading, arrows, likes, learns, speed, more ]
                               componentsJoinedByString:@"\n"]
                attributes:@{
                    NSFontAttributeName : [NSFont systemFontOfSize:12],
                    NSForegroundColorAttributeName : NSColor.labelColor,
                    NSParagraphStyleAttributeName : style
                }]];

    // The arrows picture sits at the top right of the column and the speed one at the bottom
    // right of the text, leaving the middle paragraphs the full width.
    NSLayoutManager* layout = text.layoutManager;
    NSTextContainer* container = text.textContainer;
    const CGFloat width = NSWidth(text.bounds);
    NSBezierPath* (^around)(NSRect) = ^(NSRect picture) {
        picture.origin.x -= kGap;
        picture.size.width += kGap;
        return [NSBezierPath bezierPathWithRect:picture];
    };
    CGFloat (^textBottom)(void) = ^{
        [layout ensureLayoutForTextContainer:container];
        return NSMaxY([layout usedRectForTextContainer:container]);
    };
    const NSRect arrowsRect =
        NSMakeRect(width - kArrowsSize.width, 3, kArrowsSize.width, kArrowsSize.height);
    container.exclusionPaths = @[ around(arrowsRect) ];
    // Moving the speed picture changes how the last lines wrap, and so where the text ends:
    // place it, lay out again, and repeat until the text's end stays put.
    NSRect speedRect = NSMakeRect(width - kSpeedSize.width, 0, kSpeedSize.width, kSpeedSize.height);
    CGFloat bottom = textBottom();
    for (int pass = 0; pass < 4; pass++)
    {
        speedRect.origin.y = MAX(bottom - kSpeedSize.height, NSMaxY(arrowsRect) + kGap);
        container.exclusionPaths = @[ around(arrowsRect), around(speedRect) ];
        const CGFloat newBottom = textBottom();
        if (fabs(newBottom - bottom) < 0.5)
            break;
        bottom = newBottom;
    }

    // The pictures come from our bundle: in the screensaver the main bundle is the host's.
    NSBundle* bundle = [NSBundle bundleForClass:[self class]];
    NSImageView* (^picture)(NSString*, NSRect) = ^(NSString* name, NSRect place) {
        NSImageView* view = [[NSImageView alloc] initWithFrame:place];
        view.image = [bundle imageForResource:name];
        view.imageScaling = NSImageScaleProportionallyUpOrDown;
        return view;
    };
    // The text view is flipped, so these frames are measured from its top, as the text is.
    [text addSubview:picture(@"keys-arrows", arrowsRect)];
    [text addSubview:picture(@"keys-speed", speedRect)];
    [controlsKeysView addSubview:text];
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
    // Hidden, the heading still holds its place, so the box under it doesn't move.
    signInHeading.hidden = EDreamClient::IsLoggedIn();
    // Send code and Verify sit on the Code row; Sign out, with that row gone, at the bottom right.
    signOutAtBottom.priority = EDreamClient::IsLoggedIn() ? 900 : 250;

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
            loginTestStatusText.stringValue = @"Check your email for a 6-digit, one-time code";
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

    [self updateDefaultButton];
}

// Return goes to the default (blue) button: OK once signed in or just signed out,
// otherwise Send code / Validate. Escape cancels via the monitor in awakeFromNib.
- (void)updateDefaultButton
{
    BOOL okIsDefault = EDreamClient::IsLoggedIn() || m_justSignedOut;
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

    contentFldr.stringValue = StoredContentFolder().stringByAbbreviatingWithTildeInPath;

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

    // The default folder is saved as none chosen, so it keeps following the default.
    NSString* contentFolder = contentFldr.stringValue.stringByStandardizingPath;
    NSString* defaultFolder = DefaultContentFolder();
    if (defaultFolder && contentFolder.length &&
        Cache::PathManager::sameFolder(PathFromField(contentFldr), defaultFolder.UTF8String))
        contentFolder = @"";
    ESScreensaver_SetStringSetting("settings.content.sheepdir", contentFolder.UTF8String);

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
    
    
    ESScreensaver_SetBoolSetting("settings.app.log", debugLog.state);

    ESScreensaver_SetStringSetting("settings.content.server", serverField.stringValue.UTF8String);
    
    ESScreensaver_SetBoolSetting("settings.app.auto_install_screensaver", installAndUpdateScreensaverButton.state);
    const bool keptScreensaverEnabled =
        ESScreensaver_GetBoolSetting("settings.app.keep_screensaver_enabled", false);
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

- (IBAction)restartLogin:(id)__unused sender
{
    // Restart validation
    m_loginWasSuccessful = false;
    m_sentCode = false;
    digitCodeTextField.stringValue = @"";
    [self updateAuthUI];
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

- (IBAction)validateLogin:(id)__unused sender
{
    if (m_authBusy)
        return;

    if (EDreamClient::IsLoggedIn())
    {
        // Store the current email before signing out
        m_previousLoginEmail = [emailTextField.stringValue copy];

        [self runAuthRequest:^{
            EDreamClient::SignOut();
        } then:^{
            self->m_sentCode = false;
            self->digitCodeTextField.stringValue = @"";
            self->m_justSignedOut = !EDreamClient::IsLoggedIn();
            [self updateAuthUI];
        }];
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
            m_justSignedOut = NO;
            auto result = std::make_shared<EDreamClient::SendCodeResult>();
            [self runAuthRequest:^{
                *result = EDreamClient::SendCode();
            } then:^{
                if (result->success) {
                    self->m_sentCode = true;
                    [self updateAuthUI];
                } else {
                    self->m_sentCode = false;
                    self->loginStatusImage.image = self->redImage;
                    MagicLink_ShowSendFailureAlert(self.window, *result);
                    // Back to the email field, enabled, for another try.
                    [self updateAuthUI];
                }
            }];
        } else {
            if (digitCodeTextField.stringValue.length != 6) {
                return;
            }

            // Try validating code
            const std::string code = digitCodeTextField.stringValue.UTF8String;
            auto validateResult = std::make_shared<EDreamClient::ValidateCodeResult>();
            [self runAuthRequest:^{
                *validateResult = EDreamClient::ValidateCodeDetailed(code);
            } then:^{
                if (validateResult->success) {
                    // Login successful
                    self->m_sentCode = false;
                    self->m_loginWasSuccessful = true;

                    // Check if the email has changed from the previous login
                    if (self->m_previousLoginEmail &&
                        ![self->m_previousLoginEmail isEqualToString:self->emailTextField.stringValue]) {
                        [self showRestartMessageAndRelaunch];
                    }

                    EDreamClient::DidSignIn(); // Let client know we signed in

                    [self updateAuthUI];
                } else {
                    // Code validation failed
                    self->m_loginWasSuccessful = false;
                    MagicLink_ShowValidateFailureAlert(self.window, *validateResult);
                    [self updateAuthUI];
                }
            }];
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
    if (notification.object == emailTextField) {
        if (m_justSignedOut) {
            m_justSignedOut = NO;
            [self updateDefaultButton];
        }
        return;
    }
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
#ifndef SCREEN_SAVER
                // The settings sheet is still open, so terminate: would refuse. Stop the
                // engine's threads before exit() runs static destructors (#918).
                [ESScreensaverView shutDownEngineBeforeExit];
#endif
                exit(0);
            });
        }
    }];
}

@end
