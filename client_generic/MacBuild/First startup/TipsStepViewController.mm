//
//  TipsStepViewController.mm
//  infinidream
//

#import "TipsStepViewController.h"
#import "StartupWindowController.h"

#include "../KeysHelpApple.inl"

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

- (IBAction)next:(id)sender {
    StartupWindowController *windowController = (StartupWindowController *)self.view.window.windowController;
    [windowController showThanksStep];
}

@end
