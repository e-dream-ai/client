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

// MARK: OTPCodeField
// The code field: six boxes, one per digit, with an ordinary text field over them. The
// digits are fixed-width and spaced at the boxes' pitch, so each lands in its box, and
// typing, selecting and pasting are the text field's own.

static const NSInteger kOTPDigits = 6;
static const CGFloat kOTPBoxW = 32, kOTPBoxGap = 6, kOTPBoxRadius = 6, kOTPFontSize = 26;

static NSFont *OTPFont(void) {
    return [NSFont monospacedDigitSystemFontOfSize:kOTPFontSize weight:NSFontWeightRegular];
}

static CGFloat OTPDigitWidth(void) {
    return [@"0" sizeWithAttributes:@{NSFontAttributeName : OTPFont()}].width;
}

// The same font with every glyph one box pitch wide: a digit set in it takes up its whole
// box and gap, so the cursor after it stands where the next box's digit will start.
static NSFont *OTPSpacedFont(void) {
    NSFontDescriptor *descriptor = [OTPFont().fontDescriptor fontDescriptorByAddingAttributes:@{
        NSFontFixedAdvanceAttribute : @(kOTPBoxW + kOTPBoxGap)
    }];
    return [NSFont fontWithDescriptor:descriptor size:kOTPFontSize] ?: OTPFont();
}

@interface OTPCodeFieldCell : NSTextFieldCell
@end

@implementation OTPCodeFieldCell

// Where the text goes, drawn or edited: centered in the boxes' height, and starting where
// a digit is centered in the first box. (2 is the text container's line padding.)
- (NSRect)textRectForBounds:(NSRect)bounds {
    NSFont *font = OTPFont();
    CGFloat lineH = ceil(font.ascender - font.descender + font.leading);
    CGFloat left = floor((kOTPBoxW - OTPDigitWidth()) / 2) - 2;
    return NSMakeRect(NSMinX(bounds) + left, NSMinY(bounds) + floor((NSHeight(bounds) - lineH) / 2),
                      NSWidth(bounds) - left, lineH);
}

- (NSRect)drawingRectForBounds:(NSRect)bounds {
    return [self textRectForBounds:bounds];
}

- (NSRect)titleRectForBounds:(NSRect)bounds {
    return [self textRectForBounds:bounds];
}

- (void)editWithFrame:(NSRect)rect inView:(NSView *)view editor:(NSText *)editor
             delegate:(id)delegate event:(NSEvent *)event {
    [super editWithFrame:[self textRectForBounds:rect] inView:view editor:editor
                delegate:delegate event:event];
}

- (void)selectWithFrame:(NSRect)rect inView:(NSView *)view editor:(NSText *)editor
               delegate:(id)delegate start:(NSInteger)start length:(NSInteger)length {
    [super selectWithFrame:[self textRectForBounds:rect] inView:view editor:editor
                  delegate:delegate start:start length:length];
}

@end

@interface OTPCodeField : NSTextField
@end

@implementation OTPCodeField

- (void)awakeFromNib {
    [super awakeFromNib];
    self.bordered = NO;
    self.bezeled = NO;
    self.drawsBackground = NO;
    self.alignment = NSTextAlignmentLeft;
    self.focusRingType = NSFocusRingTypeNone;
    self.font = OTPFont();
    // The spacing is a text attribute (the font), so the field has to keep attributes while editing.
    self.allowsEditingTextAttributes = YES;
    self.importsGraphics = NO;
}

- (NSDictionary *)attributesSpaced:(BOOL)spaced {
    NSMutableParagraphStyle *style = [[NSMutableParagraphStyle alloc] init];
    style.alignment = NSTextAlignmentLeft;
    style.lineBreakMode = NSLineBreakByClipping;
    return @{
        NSFontAttributeName : spaced ? OTPSpacedFont() : OTPFont(),
        NSForegroundColorAttributeName :
            self.enabled ? NSColor.controlTextColor : NSColor.disabledControlTextColor,
        NSParagraphStyleAttributeName : style,
    };
}

// Every digit but the last is as wide as the box pitch; the last is its own width, so
// the cursor after it stays in its box.
- (void)spaceText:(NSMutableAttributedString *)text {
    NSUInteger n = text.length;
    NSUInteger spaced = MIN(n, (NSUInteger)(kOTPDigits - 1));
    [text setAttributes:[self attributesSpaced:YES] range:NSMakeRange(0, spaced)];
    [text setAttributes:[self attributesSpaced:NO] range:NSMakeRange(spaced, n - spaced)];
}

// Re-apply the spacing: to the field editor while editing, else to the field's own text.
- (void)respace {
    NSTextView *editor = (NSTextView *)self.currentEditor;
    if ([editor isKindOfClass:[NSTextView class]]) {
        NSTextStorage *storage = editor.textStorage;
        [storage beginEditing];
        [self spaceText:storage];
        [storage endEditing];
        editor.typingAttributes =
            [self attributesSpaced:storage.length < (NSUInteger)(kOTPDigits - 1)];
    } else {
        NSMutableAttributedString *text =
            [[NSMutableAttributedString alloc] initWithString:super.stringValue];
        [self spaceText:text];
        [super setAttributedStringValue:text];
    }
}

- (void)setStringValue:(NSString *)value {
    [super setStringValue:value];
    [self respace];
}

- (void)setEnabled:(BOOL)enabled {
    [super setEnabled:enabled];
    [self respace];
}

// A text field selects all its text when it takes the focus. Here the cursor goes to the
// end instead: a wrong code comes back ready to be corrected, not to be typed over.
- (void)cursorToEnd {
    NSText *editor = self.currentEditor;
    editor.selectedRange = NSMakeRange(editor.string.length, 0);
}

- (BOOL)becomeFirstResponder {
    BOOL became = [super becomeFirstResponder];
    if (became) {
        [self respace];
        [self cursorToEnd];
    }
    return became;
}

- (void)selectText:(id)sender {
    [super selectText:sender];
    [self cursorToEnd];
}

// After the delegate has dropped anything that isn't one of six digits.
- (void)textDidChange:(NSNotification *)notification {
    [super textDidChange:notification];
    [self respace];
}

- (void)drawRect:(NSRect)dirtyRect {
    for (NSInteger i = 0; i < kOTPDigits; i++) {
        NSRect box = NSMakeRect((CGFloat)i * (kOTPBoxW + kOTPBoxGap), 0, kOTPBoxW, NSHeight(self.bounds));
        NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(box, 0.5, 0.5)
                                                             xRadius:kOTPBoxRadius
                                                             yRadius:kOTPBoxRadius];
        [NSColor.textBackgroundColor setFill];
        [path fill];
        [NSColor.separatorColor setStroke];
        [path stroke];
    }
    [super drawRect:dirtyRect];
}

@end
// MARK: end OTPCodeField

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
        ? [NSString stringWithFormat:@"Enter the 6-digit, one-time code we sent to\n%@", email]
        : @"Enter the 6-digit, one-time code we sent to your email";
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
