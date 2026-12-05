//
//  StartupWindowController.m
//  infinidream
//
//  Created by Guillaume Louel on 17/06/2025.
//

#import "StartupWindowController.h"
#import "EmailStepViewController.h"
#import "CodeStepViewController.h"
#import "TipsStepViewController.h"
#import "ThanksStepViewController.h"
#import <QuartzCore/QuartzCore.h>

@interface StartupWindow : NSWindow
@end

@implementation StartupWindow

- (BOOL)canBecomeKeyWindow {
    return YES;
}

- (BOOL)canBecomeMainWindow {
    return YES;
}

@end


@interface StartupWindowController ()
@property (weak) IBOutlet NSView *containerView;
@property (strong) EmailStepViewController *emailStepVC;
@property (strong) CodeStepViewController *codeStepVC;
@property (strong) TipsStepViewController *tipsStepVC;
@property (strong) ThanksStepViewController *thanksStepVC;
@property (strong) NSViewController *currentStepVC;
@property (weak) IBOutlet NSButton *skipButton;
@property (weak) IBOutlet NSImageView *headerIcon;
@property (strong) NSImage *appIcon;
@property (strong) NSImage *logo;

@end

@implementation StartupWindowController

- (void)windowDidLoad {
    [super windowDidLoad];

    // Make it a modal
    self.window.level = NSModalPanelWindowLevel;

    // Header icon follows the theme; see updateHeaderIcon.
    self.appIcon = self.headerIcon.image;
    self.logo = [[NSBundle bundleForClass:[self class]] imageForResource:@"logo"];
    self.headerIcon.wantsLayer = YES;
    self.headerIcon.layer.cornerCurve = kCACornerCurveContinuous;
    self.headerIcon.layer.masksToBounds = YES;
    [self updateHeaderIcon];
    [self.window addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:nil];

    // Hide skip button to prevent crash when clicked during async operations
    // [_skipButton setHidden:YES];

    self.emailStepVC = [[EmailStepViewController alloc] init];
    self.codeStepVC = [[CodeStepViewController alloc] init];
    self.tipsStepVC = [[TipsStepViewController alloc] init];
    self.thanksStepVC = [[ThanksStepViewController alloc] init];

    // Show first step
    [self showEmailStep];
}

- (void)dealloc {
    if (self.isWindowLoaded)
        [self.window removeObserver:self forKeyPath:@"effectiveAppearance"];
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object
                        change:(NSDictionary *)change context:(void *)context {
    [self updateHeaderIcon];
}

// Dark: the circular logo with its transparent corners, straight on the dark
// window. Light: the app icon, whose art is a full-bleed square, clipped to
// a rounded rect like the Dock (22.37% is the macOS app icon corner radius).
- (void)updateHeaderIcon {
    NSAppearanceName name = [self.window.effectiveAppearance
        bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    BOOL dark = [name isEqualToString:NSAppearanceNameDarkAqua] && self.logo;
    self.headerIcon.image = dark ? self.logo : self.appIcon;
    self.headerIcon.layer.cornerRadius = dark ? 0 : 0.2237 * NSWidth(self.headerIcon.bounds);
}

- (void)switchToViewController:(NSViewController *)newVC {
    // NSAnimationContext version with completion handler
    NSViewController *oldVC = self.currentStepVC;
    
    if (oldVC) {
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext *context) {
            context.duration = 0.3;
            context.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
            [[oldVC.view animator] setAlphaValue:0.0];
        } completionHandler:^{
            [oldVC.view removeFromSuperview];
            [self addAndCenterNewView:newVC];
        }];
    } else {
        [self addAndCenterNewView:newVC];
    }
    
    // Basic non animated swap
    /*
    // Remove current view
    if (self.currentStepVC) {
        [self.currentStepVC.view removeFromSuperview];
    }
    
    // Add new view
    self.currentStepVC = newVC;

    // Center view controller
    NSSize containerSize = self.containerView.bounds.size;
    NSSize viewSize = newVC.view.frame.size;
    
    NSRect centeredFrame = NSMakeRect(
        (containerSize.width - viewSize.width) / 2,
        (containerSize.height - viewSize.height) / 2,
        viewSize.width,
        viewSize.height
    );
    
    newVC.view.frame = centeredFrame;
    [self.containerView addSubview:newVC.view];
    */
}

- (void)addAndCenterNewView:(NSViewController *)newVC {
    self.currentStepVC = newVC;
    
    // Center the view
    NSSize containerSize = self.containerView.bounds.size;
    NSSize viewSize = newVC.view.frame.size;
    
    NSRect centeredFrame = NSMakeRect(
        (containerSize.width - viewSize.width) / 2,
        (containerSize.height - viewSize.height) / 2,
        viewSize.width,
        viewSize.height
    );
    
    newVC.view.frame = centeredFrame;
    newVC.view.alphaValue = 0.0; // Start transparent
    [self.containerView addSubview:newVC.view];
    
    // Fade in new view using NSAnimationContext
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *context) {
        context.duration = 0.3;
        context.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        [[newVC.view animator] setAlphaValue:1.0];
    } completionHandler:nil];
}

- (void)showEmailStep {
    // Clear OTP when leaving the code step (e.g. Start over / Try again) so the next visit starts fresh.
    [self.codeStepVC resetVerificationInput];
    [self switchToViewController:self.emailStepVC];
}

- (void)showCodeStep {
    [self.codeStepVC resetVerificationInput];
    [self switchToViewController:self.codeStepVC];
}

// Signed in: the two closing panels (tips, then screensaver and updates).
- (void)showTipsStep {
    [_skipButton setHidden:true];
    [self switchToViewController:self.tipsStepVC];
}

- (void)showThanksStep {
    [_skipButton setHidden:true];
    [self switchToViewController:self.thanksStepVC];
}

- (IBAction)dismissSheet:(id)sender {
    [self.window.sheetParent endSheet:self.window returnCode:NSModalResponseCancel];
}
@end
