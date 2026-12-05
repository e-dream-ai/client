//
//  CodeStepViewController.m
//  infinidream
//
//  Created by Guillaume Louel on 17/06/2025.
//

#import "CodeStepViewController.h"
#import "StartupWindowController.h"
#import "ESScreensaver.h"

#include "EDreamClient.h"
#include "Log.h"

#include "../MagicLinkAuthAlertsApple.inl"

@interface CodeStepViewController () <NSTextFieldDelegate>
@property (weak) IBOutlet NSTextField *otpTextField;
@property (weak) IBOutlet NSTextField *promptLabel;
@property (weak) IBOutlet NSButton *verifyButton;
@property (weak) IBOutlet NSProgressIndicator *progressIndicator;
@property (weak) IBOutlet NSTextField *errorLabel;

@end

@implementation CodeStepViewController

- (void)resetVerificationInput {
    if (self.otpTextField) {
        self.otpTextField.stringValue = @"";
        self.otpTextField.enabled = YES;
    }
    if (self.verifyButton) {
        self.verifyButton.enabled = NO;
    }
    if (self.progressIndicator) {
        [self.progressIndicator stopAnimation:nil];
        self.progressIndicator.hidden = YES;
    }
    if (self.errorLabel) {
        self.errorLabel.hidden = YES;
    }
}

- (void)showValidationFailurePopupForResult:(const EDreamClient::ValidateCodeResult&)result
{
    MagicLink_ShowValidateFailureAlert(self.view.window, result);
}

- (void)viewDidLoad {
    [super viewDidLoad];
    
    self.otpTextField.delegate = self;
    self.verifyButton.enabled = NO; // Disable until 6 digits entered
    
    // Hide error/progress
    self.errorLabel.hidden = YES;
    self.progressIndicator.hidden = YES;
}

// The prompt names the address the code went to, on its own line, so a typo shows.
// Set on each appearance: Start over can come back here with another address.
- (void)viewWillAppear {
    [super viewWillAppear];

    NSString *email = (__bridge_transfer NSString *)
        ESScreensaver_CopyGetStringSetting("settings.generator.nickname", "");
    // Two lines at most: a long address ends in an ellipsis instead of pushing into the field.
    self.promptLabel.maximumNumberOfLines = 2;
    self.promptLabel.cell.truncatesLastVisibleLine = YES;
    self.promptLabel.stringValue = email.length
        ? [NSString stringWithFormat:@"Enter the 6-digit code we sent to\n%@", email]
        : @"Enter the 6-digit code we sent to your email";
}

- (void)viewDidAppear {
    [super viewDidAppear];
    [self.view.window makeFirstResponder:self.otpTextField];
}

- (IBAction)verifyButtonClicked:(id)sender {
    /*
    // Auto move to tips step
    StartupWindowController *windowController = (StartupWindowController *)self.view.window.windowController;
    [windowController showTipsStep];
    */
     
    NSString *code = self.otpTextField.stringValue;

    // Show loading state
    self.verifyButton.enabled = NO;
    self.otpTextField.enabled = NO;
    if (self.progressIndicator) {
        self.progressIndicator.hidden = NO;
        [self.progressIndicator startAnimation:nil];
    }
    if (self.errorLabel) {
        self.errorLabel.hidden = YES;
    }
    
    // Run ValidateCode in background to avoid blocking UI
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        // For testing: 5 second pause instead of actual call
        //[NSThread sleepForTimeInterval:5.0];
        //bool success = true; // Simulate success for testing
        EDreamClient::ValidateCodeResult validateResult =
            EDreamClient::ValidateCodeDetailed(std::string(code.UTF8String));
        
        // Return to main thread for UI updates
        dispatch_async(dispatch_get_main_queue(), ^{
            // Hide loading state
            self.verifyButton.enabled = YES;
            self.otpTextField.enabled = YES;
            if (self.progressIndicator) {
                [self.progressIndicator stopAnimation:nil];
                self.progressIndicator.hidden = YES;
            }
            
            if (validateResult.success) {
                // Mark first time setup as complete
                ESScreensaver_SetBoolSetting("settings.app.firsttimesetup", true);
                
                // Notify that we've signed in
                EDreamClient::DidSignIn();
                
                // Move to tips step
                StartupWindowController *windowController = (StartupWindowController *)self.view.window.windowController;
                [windowController showTipsStep];
            } else {
                // Under the field goes one short line, as on Windows; the alert has the advice.
                NSString *brief = validateResult.message.empty()
                    ? nil : [NSString stringWithUTF8String:validateResult.message.c_str()];
                [self showError:brief.length > 0 ? brief : @"Sign-in failed."];
                [self showValidationFailurePopupForResult:validateResult];
                [self.view.window makeFirstResponder:self.otpTextField];
            }
        });
    });
}

- (void)showError:(NSString *)error {
    if (self.errorLabel) {
        self.errorLabel.stringValue = error;
        self.errorLabel.textColor = NSColor.systemRedColor;
        self.errorLabel.hidden = NO;
    } else {
        // Fallback to alert if no error label
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"Error";
        alert.informativeText = error;
        alert.alertStyle = NSAlertStyleWarning;
        [alert addButtonWithTitle:@"OK"];
        [alert runModal];
    }
}

- (IBAction)tryAgain:(id)sender {
    StartupWindowController *windowController = (StartupWindowController *)self.view.window.windowController;
    [windowController showEmailStep];
}


#pragma mark - NSTextFieldDelegate
- (BOOL)control:(NSControl *)control textShouldBeginEditing:(NSText *)fieldEditor {
    return YES;
}

- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView doCommandBySelector:(SEL)commandSelector {
    // Handle return key
    if (commandSelector == @selector(insertNewline:)) {
        if (self.otpTextField.stringValue.length == 6) {
            [self verifyButtonClicked:nil];
        }
        return YES;
    }
    return NO;
}

- (void)controlTextDidChange:(NSNotification *)notification {
    NSTextField *textField = notification.object;
    NSString *text = textField.stringValue;
    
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
        textField.stringValue = numbersOnly;
    }
    
    // Enable/disable verify button
    self.verifyButton.enabled = (numbersOnly.length == 6);
   
}

@end
