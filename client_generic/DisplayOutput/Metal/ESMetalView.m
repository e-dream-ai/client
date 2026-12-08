#import "ESMetalView.h"
#import <Cocoa/Cocoa.h>

@implementation ESMetalView
{
    id<MTLRenderPipelineState> _pipelineState;
    id<MTLCommandQueue> _commandQueue;
    id<MTLTexture> _texture;
    NSTimer* _redrawTimer;
}

- (instancetype)initWithFrame:(NSRect)frameRect
{
    self = [super initWithFrame:frameRect];
    if (self)
    {
        self.wantsLayer = YES;
        _device = MTLCreateSystemDefaultDevice();
        _commandQueue = [self.device newCommandQueue];
        CAMetalLayer* metalLayer = [CAMetalLayer layer];
        metalLayer.delegate = self;
        metalLayer.device = _device;
        metalLayer.contentsScale = [NSScreen mainScreen].backingScaleFactor;

        metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        metalLayer.framebufferOnly = NO;
        metalLayer.shouldRasterize = NO;
        [self.layer addSublayer:metalLayer];
        
        _redrawTimer = [NSTimer scheduledTimerWithTimeInterval:(1.0 / 60.0)
                                                        target:self
                                                      selector:@selector(redraw)
                                                      userInfo:nil
                                                       repeats:YES];
        [self viewDidEndLiveResize];
        [self redraw];
    }
    [self setNeedsDisplay:YES];

    return self;
}

- (void)setPreferredFramesPerSecond:(NSInteger)preferredFramesPerSecond
{
    [_redrawTimer invalidate];
    _redrawTimer =
        [NSTimer scheduledTimerWithTimeInterval:(1.0 / preferredFramesPerSecond)
                                         target:self
                                       selector:@selector(redraw)
                                       userInfo:nil
                                        repeats:YES];
    _preferredFramesPerSecond = preferredFramesPerSecond;
}

- (void)stopRedrawTimer
{
    [_redrawTimer invalidate];
    _redrawTimer = nil;
}

- (void)redraw
{
    [self setNeedsDisplay:YES];
}

// Sized for this view's own screen. The main screen's scale, used before, drew a Retina
// display at half its resolution, or a non-Retina one at twice it, when the two were mixed.
// The window's own backingScaleFactor can't be used either: a screen saver window often has
// no screen, and then reports the wrong scale.
- (void)setScreenScale:(CGFloat)screenScale
{
    if (screenScale == _screenScale)
        return;
    _screenScale = screenScale;
    [self viewDidEndLiveResize];
}

- (void)viewDidEndLiveResize
{
    [super viewDidEndLiveResize];
    CAMetalLayer* metalLayer = (CAMetalLayer*)self.layer.sublayers[0];
    const CGFloat scale =
        _screenScale > 0 ? _screenScale : [NSScreen mainScreen].backingScaleFactor;
    CGSize size = self.bounds.size;
    size.width *= scale;
    size.height *= scale;
    metalLayer.contentsScale = scale;
    metalLayer.drawableSize = size;
}

- (void)drawRect:(NSRect)dirtyRect
{
    CAMetalLayer* metalLayer = (CAMetalLayer*)self.layer.sublayers[0];
    metalLayer.bounds = self.layer.bounds;
    metalLayer.frame = self.bounds;
    // Only for this frame, as MTKView does. Kept until the next one, a nil from nextDrawable
    // left last frame's drawable in place, and the renderer presented it again instead of
    // skipping the frame. Holding it also left one drawable fewer in the layer's pool of
    // three, which made a nil more likely (code review M6).
    _currentDrawable = [metalLayer nextDrawable];
    [self.delegate drawInMetalView:self];
    _currentDrawable = nil;
}

- (void)drawLayer:(CALayer*)layer inContext:(CGContextRef)ctx
{
    NSRect rect = self.bounds;
    rect.origin.x = 0;
    rect.origin.y = 0;
    [self drawRect:rect];
}

- (BOOL)needsDisplay
{
    return NO;
}

@end
