//
//  TipsStepViewController.mm
//  infinidream
//

#import "TipsStepViewController.h"

#include "../KeysHelpApple.inl"
#import "ESScreensaver.h"

static const char* const kSkipTipsSetting = "settings.app.skip_wizard_tips";

@interface TipsStepViewController ()
@property (weak) IBOutlet NSView *keysView; // left column, filled by KeysHelp_Build
// Right column: their words come from ControlsHelpText.h.
@property (weak) IBOutlet NSTextField *playlistText;
@property (weak) IBOutlet NSButton *playlistButton;
@property (weak) IBOutlet NSTextField *remoteText;
@property (weak) IBOutlet NSButton *remoteButton;
@end

@implementation TipsStepViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    ControlsHelp_SetTexts(self.playlistText, self.playlistButton, self.remoteText, self.remoteButton);
    [self addSkipTipsCheckbox];
}

// "Don't show this again" at the lower left, level with Dream on!, which moves from the
// middle (as in the xib) to the lower right: once checked, later
// sign-ins (after Sign out or Sign in in the settings, which restart the app) end the setup
// after the code (StartupWindowController -showTipsStep). Made here, not in the xib.
- (void)addSkipTipsCheckbox {
    NSButton* dreamOn = nil;
    for (NSView* view in self.view.subviews)
        if ([view isKindOfClass:NSButton.class] && ((NSButton*)view).action == @selector(dreamOn:))
            dreamOn = (NSButton*)view;

    NSButton* checkbox = [NSButton checkboxWithTitle:@"Don\u2019t show this again"
                                              target:self
                                              action:@selector(skipTipsChanged:)];
    checkbox.state = ESScreensaver_GetBoolSetting(kSkipTipsSetting, false) ? NSControlStateValueOn
                                                                           : NSControlStateValueOff;
    checkbox.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:checkbox];
    [checkbox.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor constant:16].active = YES;
    if (dreamOn)
    {
        [checkbox.centerYAnchor constraintEqualToAnchor:dreamOn.centerYAnchor].active = YES;
        for (NSLayoutConstraint* constraint in self.view.constraints)
            if (constraint.firstItem == dreamOn && constraint.firstAttribute == NSLayoutAttributeCenterX)
                constraint.active = NO;
        [dreamOn.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor constant:-16].active = YES;
    }
    else
        [checkbox.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor constant:-14].active = YES;
}

- (void)skipTipsChanged:(NSButton*)sender {
    ESScreensaver_SetBoolSetting(kSkipTipsSetting, sender.state == NSControlStateValueOn);
}

// The same content as the settings' Controls tab. Built once the column has its size.
- (void)viewDidLayout {
    [super viewDidLayout];
    KeysHelp_Build(self.keysView, [NSBundle bundleForClass:[self class]], 12);
}

- (IBAction)openRemote:(id)sender {
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/rc"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/rc"]];
#endif
}

- (IBAction)openPlaylistBrowser:(id)sender {
#ifdef STAGE
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://stage.infinidream.ai/playlists"]];
#else
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://alpha.infinidream.ai/playlists"]];
#endif
}

// Ends the setup. The app installs and selects the screensaver itself at start.
- (IBAction)dreamOn:(id)sender {
    [self.view.window.sheetParent endSheet:self.view.window returnCode:NSModalResponseOK];
}

@end
