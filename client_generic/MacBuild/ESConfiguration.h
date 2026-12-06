#import "Sparkle/Sparkle.h"
#import <Cocoa/Cocoa.h>

@interface ESConfiguration : NSWindowController <NSTextFieldDelegate>
{
    // IBOutlet NSMatrix* displayMode;

    IBOutlet NSTextField* playerFPS;
    IBOutlet NSButton* synchronizeVBL;
    IBOutlet NSButton* blackoutMonitors;
    IBOutlet NSButton* preserveAR;
    IBOutlet NSButton* rotatePortrait;
    IBOutlet NSButton* syphonOutput;
    IBOutlet NSButton* syphonLink;  // "Syphon" after the checkbox, opens its site

    // login buttons
    IBOutlet NSButton* signInButton;
    __weak IBOutlet NSButton *retryLoginButton;

    // login fields
    IBOutlet NSTextField* emailTextField;
    __weak IBOutlet NSTextField *digitCodeTextField;
    
    
    __weak IBOutlet NSButton *createAccountButton;
    
    // login labels
    IBOutlet NSTextField* emailLabel;
    IBOutlet NSTextField* digitCodeLabel;

    // needs cheking, this definitely changed in modern macOS
    IBOutlet NSButton* useProxy;
    IBOutlet NSTextField* proxyHost;
    IBOutlet NSTextField* proxyLogin;
    IBOutlet NSSecureTextField* proxyPassword;

    //IBOutlet NSMatrix* cacheType;
    //IBOutlet NSFormCell* cacheSize;
    
    
    __weak IBOutlet NSMatrix *cacheTypeMatrix;
    __weak IBOutlet NSTextField *cacheSizeField;
    
    
    IBOutlet NSTextField* contentFldr;
    // Red lines on the Disk tab: a disk problem, and a content folder problem (#603).
    IBOutlet NSTextField* diskErrorText;
    IBOutlet NSTextField* contentFolderErrorText;
    IBOutlet NSButton* useDefaultContentFolderButton;
    IBOutlet NSButton* debugLog;

    IBOutlet NSTextField* membershipText;

    IBOutlet NSTextField* version;

    IBOutlet NSTextField* flockSizeText;

    IBOutlet NSTextField* loginTestStatusText;

    IBOutlet NSImageView* loginStatusImage;


    IBOutlet NSTextField* serverLabel;
    IBOutlet NSTextField* serverField;

    IBOutlet NSButton* okButton;
    IBOutlet NSButton* cancelButton;

    IBOutlet NSTabView* tabView;
    // Account tab: "Sign In" above the box, shown only while signed out.
    __weak IBOutlet NSTextField* signInHeading;
    // Account tab: holds signInButton at the bottom right of the box. Weaker than the
    // constraint that puts it on the Code row, until -updateAuthUI raises it for Sign out.
    __weak IBOutlet NSLayoutConstraint* signOutAtBottom;
    // Controls tab, left column: filled by -buildKeysHelp.
    __weak IBOutlet NSView* controlsKeysView;
    // Controls tab, right column: their words come from ControlsHelpText.h.
    __weak IBOutlet NSTextField* controlsPlaylistText;
    __weak IBOutlet NSButton* controlsPlaylistButton;
    __weak IBOutlet NSTextField* controlsRemoteText;
    __weak IBOutlet NSButton* controlsRemoteButton;

    
    __weak IBOutlet NSButton *installAndUpdateScreensaverButton;
    
    __weak IBOutlet NSButton *keepScreensaverEnabledButton;
    
    NSString* m_origNickname;
    NSString* m_previousLoginEmail;
    
    NSMutableData* m_httpData;

    NSImage* redImage;
    NSImage* yellowImage;
    NSImage* greenImage;

    NSTimer* m_checkTimer;

    BOOL m_checkingLogin;
    BOOL m_loginWasSuccessful;
    
    BOOL m_sentCode;

    // A confirmation or a content folder move is under way: OK waits for it.
    BOOL m_confirming;
}

- (IBAction)ok:(id)sender;
- (IBAction)cancel:(id)sender;
- (IBAction)goToCreateAccountPage:(id)sender;
- (IBAction)goToLearnMorePage:(id)sender;
- (IBAction)goToHelpPage:(id)sender;
- (IBAction)openRemoteControl:(id)sender;
- (IBAction)openBrowsePlaylist:(id)sender;
- (IBAction)openSyphonSite:(id)sender;
- (IBAction)chooseContentFolder:(id)sender;
- (IBAction)restartLogin:(id)sender;
- (IBAction)validateLogin:(id)sender;
- (IBAction)installAndUpdateScreensaver:(id)sender;
- (IBAction)keepScreensaverEnabled:(id)sender;


- (void)fixFlockSize;
- (void)awakeFromNib;
- (void)loadSettings;
- (void)saveSettings;

- (void)dealloc;
- (void)showRestartMessageAndRelaunch;

@end
