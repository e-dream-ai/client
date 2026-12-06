#pragma once
// KeysHelpApple.inl — include from .mm after AppKit.
// The keyboard help shown in the settings' Controls tab and on the wizard's tips panel:
// six short paragraphs with two pictures made from the OSD icons, the text flowing
// around them.

#import <AppKit/AppKit.h>

#include "../Client/ControlsHelpText.h"

namespace {

// Fills `host` (empty, and already at its final size) with the help. The pictures come
// from `bundle`: ours, since in the screensaver the main bundle is the host's.
static void KeysHelp_Build(NSView* host, NSBundle* bundle, CGFloat fontSize)
{
    if (!host || host.subviews.count)
        return;

    static const CGFloat kInset = 8, kGap = 8;
    static const NSSize kArrowsSize = {84, 84}, kSpeedSize = {96, 48};
    NSMutableArray<NSString*>* paragraphs = [NSMutableArray array];
    for (const char* paragraph : ControlsHelp::kKeysParagraphs)
        [paragraphs addObject:@(paragraph)];

    // Placed so its first line and left edge match the label in the right column.
    // The column is not flipped: y is the gap under the text, and the height sets the top.
    NSRect frame = NSInsetRect(host.bounds, kInset, 0);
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
            initWithString:[paragraphs componentsJoinedByString:@"\n"]
                attributes:@{
                    NSFontAttributeName : [NSFont systemFontOfSize:fontSize],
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

    NSImageView* (^picture)(NSString*, NSRect) = ^(NSString* name, NSRect place) {
        NSImageView* view = [[NSImageView alloc] initWithFrame:place];
        view.image = [bundle imageForResource:name];
        view.imageScaling = NSImageScaleProportionallyUpOrDown;
        return view;
    };
    // The text view is flipped, so these frames are measured from its top, as the text is.
    [text addSubview:picture(@"keys-arrows", arrowsRect)];
    [text addSubview:picture(@"keys-speed", speedRect)];
    [host addSubview:text];
}

// The right column's words: the playlist browser above, the web remote below. The nibs
// leave these labels and buttons empty.
static void ControlsHelp_SetTexts(NSTextField* playlistText, NSButton* playlistButton,
                                  NSTextField* remoteText, NSButton* remoteButton)
{
    playlistText.stringValue = @(ControlsHelp::kPlaylistText);
    playlistButton.title = @(ControlsHelp::kPlaylistButton);
    remoteText.stringValue = @(ControlsHelp::kRemoteText);
    remoteButton.title = @(ControlsHelp::kRemoteButton);
}

} // namespace
