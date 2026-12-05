//
//  StartupWindowController.h
//  infinidream
//
//  Created by Guillaume Louel on 17/06/2025.
//

#import <Cocoa/Cocoa.h>
NS_ASSUME_NONNULL_BEGIN

@interface StartupWindowController : NSWindowController

- (void)showEmailStep;
- (void)showCodeStep;
- (void)showTipsStep;
- (void)showThanksStep;

@end
NS_ASSUME_NONNULL_END
