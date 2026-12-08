#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>

@class ESMetalView;

@protocol ESMetalViewDelegate <NSObject>

/*!
 @method mtkView:drawableSizeWillChange:
 @abstract Called whenever the drawableSize of the view will change
 @discussion Delegate can recompute view and projection matricies or regenerate any buffers to be compatible with the new view size or resolution
 @param view MTKView which called this method
 @param size New drawable size in pixels
 */
- (void)mtkView:(nonnull MTKView*)view drawableSizeWillChange:(CGSize)size;

/*!
 @method drawInMTKView:
 @abstract Called on the delegate when it is asked to render into the view
 @discussion Called on the delegate when it is asked to render into the view
 */
- (void)drawInMetalView:(nonnull ESMetalView*)view;

@end

@interface ESMetalView : NSView <CALayerDelegate>
{
}

- (nonnull id)initWithFrame:(NSRect)frameRect;

/// Stop the repeating redraw timer so the runloop can idle / the process can exit.
- (void)stopRedrawTimer;

- (BOOL)needsDisplay;

@property(nonatomic, readonly, nonnull) id<MTLDevice> device;
@property(nonatomic, nullable) id<ESMetalViewDelegate> delegate;
@property(nonatomic, readonly, nullable) id<CAMetalDrawable> currentDrawable;
@property(nonatomic) NSInteger preferredFramesPerSecond;
/// The backing scale of the screen the view is on, set by its owner, which knows the screen
/// even when the window's screen is nil. 0 (the default) means the main screen's.
@property(nonatomic) CGFloat screenScale;

@end
