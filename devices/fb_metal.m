#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <TargetConditionals.h>

#include <os/lock.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "fb_display.h"
#if TARGET_OS_IPHONE
#include "fb_damage.h"
#include "frame_path.h"
#include "frame_queue.h"
#include "gpu_preview.h"
#include "gpu_stats.h"
#if HV_WDDM
#include "gpu3d_display.h"
#endif
#endif

static NSString *const kFbShaderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VOut {\n"
     "    float4 pos [[position]];\n"
     "    float2 uv;\n"
     "};\n"
     "vertex VOut fb_vs(uint vid [[vertex_id]], constant float2 &scale [[buffer(0)]]) {\n"
     "    const float2 quad[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };\n"
     "    const float2 uvs[4]  = { float2(0,1),   float2(1,1),  float2(0,0),  float2(1,0) };\n"
     "    VOut o;\n"
     "    o.pos = float4(quad[vid] * scale, 0.0, 1.0);\n"
     "    o.uv  = uvs[vid];\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fb_fs(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
     "    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
     "    float4 c = tex.sample(s, in.uv);\n"
     "    return float4(c.rgb, 1.0);\n"
     "}\n";
#if TARGET_OS_IPHONE && HV_WDDM
// Opt-in display check on a test VM. Keep only milestone bits, never
// output screen pixels. A unique token rejects older GPU completions.
static _Atomic uint64_t testStart;
static _Atomic uint32_t testState;
void hv3_start_color_test(void) {
    atomic_store(&testStart,0);
    atomic_store(&testState,1);
    atomic_store(&testStart,(uint64_t)(CACurrentMediaTime()*1000000));
}
uint32_t hv3_color_test_state(void) { return atomic_load(&testState); }

static void testWindow(id<MTLCommandBuffer> cb, id<MTLTexture> image, Hv3Frame frame) {
    uint64_t token=atomic_load_explicit(&testStart, memory_order_acquire);
    if (!token) return;
    if ((uint64_t)(CACurrentMediaTime()*1000000)-token > 60000000) {
        atomic_compare_exchange_strong(&testStart,&token,0);
        return;
    }
    if (image.pixelFormat!=MTLPixelFormatBGRA8Unorm && image.pixelFormat!=MTLPixelFormatRGBA8Unorm &&
        image.pixelFormat!=MTLPixelFormatBGRA8Unorm_sRGB && image.pixelFormat!=MTLPixelFormatRGBA8Unorm_sRGB)
        return;
    id<MTLBuffer> sample=[image.device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (!sample || !sample.contents) return;
    id<MTLBlitCommandEncoder> blit=[cb blitCommandEncoder];
    if (!blit) return;
    MTLOrigin origin=MTLOriginMake(frame.x+frame.width/2,frame.y+frame.height/2,0);
    [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:origin
        sourceSize:MTLSizeMake(1,1,1) toBuffer:sample destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:256];
    [blit endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status!=MTLCommandBufferStatusCompleted || atomic_load(&testStart)!=token) return;
        const uint8_t *p=sample.contents;
        uint32_t state=atomic_fetch_or(&testState,2u);
        if (p[0]<16 && p[1]>239 && p[2]<16) atomic_fetch_or(&testState,4u);
        if ((state&4u) && p[0]>239 && p[1]<16 && p[2]>239) {
            atomic_fetch_or(&testState,8u);
            uint64_t expected=token;
            atomic_compare_exchange_strong(&testStart,&expected,0);
        }
    }];
}

static NSString *const kDesktopShaderSource =
    @"vertex VOut fb3_vs(uint vid [[vertex_id]], constant float4 *rect [[buffer(0)]]) {\n"
     "    float2 p=float2(float(vid&1u),float(vid>>1));\n"
     "    VOut o; o.pos=float4(rect[0].xy+p*rect[0].zw,0,1);\n"
     "    o.uv=rect[1].xy+p*rect[1].zw; return o;\n"
     "}\n"
     "fragment float4 fb3_cursor(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
     "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
     "    return tex.sample(s, in.uv);\n"
     "}\n";
#endif

#if TARGET_OS_IPHONE && HV_WDDM
@interface HvFbMetalPresenter : NSObject <CAMetalDisplayLinkDelegate> {
#else
@interface HvFbMetalPresenter : NSObject {
#endif
@public
    HvFbDisplay *fb;
    os_unfair_lock lock;
    CAMetalLayer *layer;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    id<MTLTexture> texture;
    uint32_t texW, texH;
    dispatch_source_t timer;
    unsigned frameLimit;
    unsigned timerRate;
    CFTimeInterval lastFrameTime;
    _Atomic(uint64_t) framesPresented;
    uint64_t lastHash;
    BOOL lastFrameWasScanout;
    CGSize lastDrawableSize;
    BOOL lastFillsDisplay;
#if TARGET_OS_IPHONE
    // One serial queue across timer restarts. Only this queue mutates
    // the damage snapshot, textures and last-submission identity.
    dispatch_queue_t renderQueue;
    HvFbDamage damage;
    id<MTLBuffer> upload[2];
    _Atomic(unsigned) inFlight;
    _Atomic(bool) failed;
    uint64_t targetID, submittedID;
    BOOL wasPreview;
    __weak id<MTLTexture> lastPreview;
    uint32_t lastSequence;
#if HV_WDDM
    id<MTLRenderPipelineState> screen3D, pointer3D;
    uint64_t lastDesktopFrame, lastFlip;
    BOOL wasFirmware;
    CADisplayLink *displayLink; // main thread only
    _Atomic unsigned linkRate;
    _Atomic bool requested;
    _Atomic bool idle;
    _Atomic bool refreshAvailable;
    _Atomic bool direct; // each flip is presented as it arrives
    _Atomic bool missed;
    BOOL monitor; // under the presenter lock
    HvFrameQueue frames;
    // The other way to a monitor, see frame_path.h. While linkOn, only the
    // link's thread draws, and what follows down to linkFlip is its own. The
    // render queue starts and stops it.
    _Atomic bool linkOn, flipPosted;
    _Atomic uint64_t linkBeat;
    _Atomic unsigned linkBusy;
    dispatch_semaphore_t flipSignal, linkEnded;
    uint64_t linkTarget, linkShown, linkFlip;
    unsigned linkHz;
    double linkRefresh, linkNext;     // of the monitor, and when it shows next
    unsigned linkStalls;              // render queue only, like the next two
    uint64_t linkStalled;
    double linkRetry;
    os_unfair_lock pathLock; // innermost
    HvLatch latch;
    HvPathTrial trial;
#endif
#endif
}
- (instancetype)initWithDisplay:(HvFbDisplay *)display;
- (void)setTargetLayer:(CAMetalLayer *)newLayer frameLimit:(unsigned)limit;
- (void)setFrameLimit:(unsigned)limit;
- (void)tick;
#if TARGET_OS_IPHONE && HV_WDDM
- (void)requestTick;
#endif
@end

#if TARGET_OS_IPHONE && HV_WDDM
_Atomic uint32_t hv_monitor_depth;
static _Atomic uint32_t path_stats[HV_PATH_STATS];
void hv_fb_metal_path_stats(uint32_t out[HV_PATH_STATS]) {
    for (int i = 0; i < HV_PATH_STATS; i++) out[i] = atomic_load(&path_stats[i]);
}
#endif

@implementation HvFbMetalPresenter

- (instancetype)initWithDisplay:(HvFbDisplay *)display {
    if ((self = [super init])) {
        fb = display;
        lock = OS_UNFAIR_LOCK_INIT;
#if TARGET_OS_IPHONE
        renderQueue = dispatch_queue_create("me.ammaar.windowsios.fbmetal",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        atomic_init(&inFlight, 0);
        atomic_init(&failed, false);
#if HV_WDDM
        atomic_init(&linkRate, 0);
        atomic_init(&requested, false);
        atomic_init(&idle, true);
        atomic_init(&refreshAvailable, false);
        atomic_init(&direct, false);
        atomic_init(&missed, false);
        atomic_init(&linkOn, false);
        atomic_init(&flipPosted, false);
        atomic_init(&linkBeat, 0);
        atomic_init(&linkBusy, 0);
        flipSignal = dispatch_semaphore_create(0);
        linkEnded = dispatch_semaphore_create(0);
        pathLock = OS_UNFAIR_LOCK_INIT;
        hv_path_start(&trial);
        hv_latch_start(&latch);
#endif
#endif
        device = MTLCreateSystemDefaultDevice();
        if (device) {
            queue = [device newCommandQueue];
            NSError *err = nil;
            id<MTLLibrary> lib = [device newLibraryWithSource:kFbShaderSource options:nil error:&err];
            if (lib) {
                MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
                pd.vertexFunction = [lib newFunctionWithName:@"fb_vs"];
                pd.fragmentFunction = [lib newFunctionWithName:@"fb_fs"];
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&err];
            }
        }
    }
    return self;
}

#if TARGET_OS_IPHONE && HV_WDDM
// Many flips may arrive while nextDrawable is blocked. Keep a single
// outstanding refresh request and fetch the current surface on the worker.
- (void)requestTick {
    if (atomic_exchange_explicit(&requested, true, memory_order_acq_rel)) return;
    dispatch_async(renderQueue, ^{
        // Cleared first, so a flip that arrives during this tick gets another.
        atomic_store_explicit(&self->requested, false, memory_order_release);
        [self tick];
    });
}

// A flip that finds no place waits for the next report, then takes the latest
// picture. A lost report frees every place after 100 ms.
- (BOOL)monitorIsFull {
    if (hv_frames_waiting(&frames) < hv_frames_depth(&frames)) return NO;
    if (CACurrentMediaTime() - lastFrameTime > 0.1) {
        hv_frames_reset(&frames);
        return NO;
    }
    atomic_store(&missed, true);
    return hv_frames_waiting(&frames) >= hv_frames_depth(&frames); // or one was just shown
}

- (void)monitorShowed:(uint64_t)ticket submitted:(CFTimeInterval)time counted:(BOOL)counted {
    double trip = (CACurrentMediaTime() - time) * 1e6;
    if (hv_frames_shown(&frames, ticket, counted && trip > 0 && trip < 1e6 ? (uint32_t)trip : 0) &&
        atomic_exchange(&missed, false)) [self requestTick];
    atomic_store(&hv_monitor_depth, hv_frames_depth(&frames));
}

- (void)screenRefresh:(CADisplayLink *)sender {
    if (sender == displayLink && atomic_load_explicit(&linkRate, memory_order_acquire)) {
        // If this tick finds no new Windows frame, keep the opportunity
        // available. A flip later in this interval can present immediately.
        atomic_store_explicit(&refreshAvailable,true,memory_order_release);
        [self requestTick];
    }
}

// The presenter lock serializes rate requests. Only UIKit's main run loop
// owns the display link. A delayed block always uses the most recent rate.
- (void)syncDisplayLink:(unsigned)rate {
    if (atomic_exchange_explicit(&linkRate, rate, memory_order_acq_rel) == rate) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        unsigned hz = atomic_load_explicit(&self->linkRate, memory_order_acquire);
        if (!hz) {
            [self->displayLink invalidate];
            self->displayLink = nil;
            return;
        }
        if (!self->displayLink) {
            self->displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(screenRefresh:)];
            [self->displayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        }
        self->displayLink.preferredFrameRateRange = CAFrameRateRangeMake(hz>60 ? 80 : 30, hz, hz);
    });
}
#endif

- (void)updateTimerRate:(unsigned)rate {
    // The caller holds the presenter lock.
#if TARGET_OS_IPHONE && HV_WDDM
    // Keep the legacy framebuffer and preview at their original ceiling.
    // A successful native flip switches to panel-paced callbacks.
    unsigned hz = layer && lastDesktopFrame && rate >= 60 ? rate : 0;
    // The phone's display link does not follow a monitor. Windows' own flips
    // drive that layer, paced by the frames it reports as shown. The timer
    // only catches what no flip announces.
    BOOL push = hz && monitor;
    atomic_store(&direct, push);
    [self syncDisplayLink:push ? 0 : hz];
    if (push) rate = 30;
    else if (hz) {
        if (timer && timerRate) dispatch_source_set_timer(timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        timerRate = 0;
        return;
    }
    rate = MIN(rate,60u);
#endif
    if (!timer || rate == timerRate) return;
    timerRate = rate;
    uint64_t interval = NSEC_PER_SEC / rate;
    dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, interval, interval / 8);
}

- (void)backOffWhenIdle {
#if TARGET_OS_IPHONE
    unsigned idleRate = MIN(frameLimit, frameLimit > 30 ? 30 : 15);
    if (timerRate != idleRate && CACurrentMediaTime() - lastFrameTime >= 1.0) {
#if HV_WDDM
        atomic_store_explicit(&idle, true, memory_order_release);
#endif
        [self updateTimerRate:idleRate];
    }
#endif
}

- (void)setFrameLimit:(unsigned)limit {
    os_unfair_lock_lock(&lock);
    frameLimit = limit;
    [self updateTimerRate:limit];
    os_unfair_lock_unlock(&lock);
}

- (void)setTargetLayer:(CAMetalLayer *)newLayer frameLimit:(unsigned)limit {
    os_unfair_lock_lock(&lock);
    layer = newLayer;
    frameLimit = limit;
#if TARGET_OS_IPHONE
    ++targetID;
#if HV_WDDM
    monitor = [newLayer.name isEqualToString:@"monitor"];
    hv_frames_reset(&frames);
    if (monitor) { // another monitor, or another size: measure again
        os_unfair_lock_lock(&pathLock);
        hv_path_start(&trial);
        os_unfair_lock_unlock(&pathLock);
    }
    atomic_store_explicit(&idle, true, memory_order_release);
    if (!newLayer) [self syncDisplayLink:0];
#endif
#else
    lastHash = 0;
    lastDrawableSize = CGSizeZero;
#endif
    lastFrameTime = CACurrentMediaTime();
    if (layer && device) {
        dispatch_block_t cfg = ^{
            newLayer.device = self->device;
            newLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            newLayer.framebufferOnly = YES;
        };
        if ([NSThread isMainThread]) cfg();
        else dispatch_async(dispatch_get_main_queue(), cfg);

        if (!timer) {
#if TARGET_OS_IPHONE
            dispatch_queue_t q = renderQueue;
#else
            dispatch_queue_t q = dispatch_queue_create("me.ammaar.windowsios.fbmetal", DISPATCH_QUEUE_SERIAL);
#endif
            timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
            __weak HvFbMetalPresenter *weakSelf = self;
            dispatch_source_set_event_handler(timer, ^{
                [weakSelf tick];
            });
            [self updateTimerRate:frameLimit];
            dispatch_resume(timer);
        } else {
            [self updateTimerRate:frameLimit];
        }
    } else if (!layer && timer) {
        dispatch_source_cancel(timer);
        timer = nil;
        timerRate = 0;
#if TARGET_OS_IPHONE && HV_WDDM
        dispatch_async(renderQueue, ^{ [self leaveToPush]; }); // no tick will
#endif
    }
    os_unfair_lock_unlock(&lock);
}

#if TARGET_OS_IPHONE
- (void)dealloc {
    hv_fb_damage_destroy(&damage);
}

#if HV_WDDM
/* Do not compile the additional pipeline states while the legacy display
   is in use. Hardware scanout already belongs to Metal, so presenting it
   involves no staging copy or CPU cursor blend. */
- (BOOL)prepareScanout {
    if (screen3D && pointer3D) return YES;
    NSString *code = [kFbShaderSource stringByAppendingString:kDesktopShaderSource];
    id<MTLLibrary> shaderLibrary = [device newLibraryWithSource:code options:nil error:NULL];
    if (!shaderLibrary) return NO;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [shaderLibrary newFunctionWithName:@"fb3_vs"];
    pd.fragmentFunction = [shaderLibrary newFunctionWithName:@"fb_fs"];
    MTLRenderPipelineColorAttachmentDescriptor *ca = pd.colorAttachments[0];
    ca.pixelFormat = MTLPixelFormatBGRA8Unorm;
    screen3D = [device newRenderPipelineStateWithDescriptor:pd error:NULL];
    pd.fragmentFunction = [shaderLibrary newFunctionWithName:@"fb3_cursor"];
    ca.blendingEnabled = YES;
    ca.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
    ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pointer3D = [device newRenderPipelineStateWithDescriptor:pd error:NULL];
    return screen3D && pointer3D;
}

- (void)encodeScanout:(id<MTLRenderCommandEncoder>)enc source:(id<MTLTexture>)source
                frame:(Hv3Frame)frame scale:(const float *)scale cursor:(id<MTLTexture>)cursor
                 size:(CGSize)size {
    float sx=scale[0], sy=scale[1];
    float rect[8]={-sx,sy,2*sx,-2*sy,
                   (float)frame.x/source.width,(float)frame.y/source.height,
                   (float)frame.width/source.width,(float)frame.height/source.height};
    [enc setRenderPipelineState:screen3D];
    [enc setVertexBytes:rect length:sizeof rect atIndex:0];
    [enc setFragmentTexture:source atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    if (!cursor || cursor.device!=device || frame.cursor_x >= frame.width ||
        frame.cursor_y >= frame.height || frame.cursor_x <= -(int64_t)cursor.width ||
        frame.cursor_y <= -(int64_t)cursor.height) return;
    /* Clip to the desktop, including any letterbox. */
    NSUInteger x=(NSUInteger)(size.width*(1-sx)*.5);
    NSUInteger y=(NSUInteger)(size.height*(1-sy)*.5);
    [enc setScissorRect:(MTLScissorRect){x,y,(NSUInteger)size.width-2*x,(NSUInteger)size.height-2*y}];
    float icon[8]={sx*(2.f*frame.cursor_x/frame.width-1),sy*(1-2.f*frame.cursor_y/frame.height),
                   sx*2*cursor.width/frame.width,-sy*2*cursor.height/frame.height,0,0,1,1};
    [enc setRenderPipelineState:pointer3D];
    [enc setVertexBytes:icon length:sizeof icon atIndex:0];
    [enc setFragmentTexture:cursor atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}
#endif

#if HV_WDDM
// ---- Frames for a monitor through its own display link ----

- (void)path:(uint32_t)path published:(double)published shown:(double)shown {
    os_unfair_lock_lock(&pathLock);
    hv_path_report(&trial, path, published, shown);
    [self publishPath];
    os_unfair_lock_unlock(&pathLock);
}

- (void)publishPath {
    const HvPathTrial *t = &trial;
    uint32_t out[HV_PATH_STATS] = {t->settled, t->path};
    for (int p = 0; p < 2; p++) {
        out[2 + 3 * p] = t->count[p];
        out[3 + 3 * p] = t->late[p];
        out[4 + 3 * p] = t->count[p] ? (uint32_t)(t->delay[p] / t->count[p] * 1e6) : 0;
    }
    out[8] = (uint32_t)(latch.margin * 1e6);
    for (int i = 0; i < HV_PATH_STATS; i++) atomic_store(&path_stats[i], out[i]);
}

// On the render queue. Whether this tick is to draw: not while the link does.
- (BOOL)drawsHere {
    os_unfair_lock_lock(&lock);
    CAMetalLayer *to = monitor && device && queue ? layer : nil;
    uint64_t target = targetID;
    unsigned hz = MAX(frameLimit, 30u);
    os_unfair_lock_unlock(&lock);
    os_unfair_lock_lock(&pathLock);
    BOOL want = trial.path == HV_PATH_LINK;
    os_unfair_lock_unlock(&pathLock);
    want = want && to && hv3_has_frame() && !hv3_firmware_forced() &&
           !(glink_preview_enabled() && glink_preview_available());
    if (atomic_load(&linkOn)) {
        if (want && linkTarget == target && linkHz == hz) {
            if (CACurrentMediaTime() - atomic_load(&linkBeat) / 1e6 < 0.5) return NO;
            // It stopped calling, as it does while the app is not on screen.
            if (linkStalled != target) linkStalls = 0;
            linkStalled = target;
            linkRetry = CACurrentMediaTime() + 3;
            if (++linkStalls >= 4) {
                os_unfair_lock_lock(&pathLock);
                hv_path_failed(&trial, HV_PATH_LINK);
                [self publishPath];
                os_unfair_lock_unlock(&pathLock);
            }
            fprintf(stderr, "winvm: the monitor's display link stopped (%u), presenting without it\n", linkStalls);
            want = NO;
        }
        [self leaveToPush];
    }
    if (!want || (linkStalled == target && CACurrentMediaTime() < linkRetry) || ![self prepareScanout]) return YES;
    linkTarget = target;
    linkHz = hz;
    linkShown = 0;
    linkFlip = lastFlip;
    linkRefresh = 1.0 / MIN(hz, 60u);
    linkNext = 0;
    os_unfair_lock_lock(&pathLock);
    hv_latch_start(&latch);
    os_unfair_lock_unlock(&pathLock);
    atomic_store(&linkBeat, (uint64_t)(CACurrentMediaTime() * 1e6));
    atomic_store(&linkOn, true);
    NSThread *thread = [[NSThread alloc] initWithTarget:self selector:@selector(runLink:) object:to];
    thread.name = @"Monitor";
    thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [thread start];
    return NO;
}

// On the render queue. After this the layer's drawables are for ticks again.
- (void)leaveToPush {
    if (!atomic_exchange(&linkOn, false)) return;
    dispatch_semaphore_signal(flipSignal);
    dispatch_semaphore_wait(linkEnded, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    lastFlip = linkFlip;
    submittedID = 0; // draw what is there now, whatever was drawn last
    os_unfair_lock_lock(&lock);
    hv_frames_reset(&frames);
    os_unfair_lock_unlock(&lock);
}

- (void)runLink:(CAMetalLayer *)to {
    @autoreleasepool {
        CAMetalDisplayLink *link = [[CAMetalDisplayLink alloc] initWithMetalLayer:to];
        link.delegate = self;
        link.preferredFrameLatency = 1;
        link.preferredFrameRateRange = CAFrameRateRangeMake(MIN(linkHz, 60u), linkHz, linkHz);
        [link addToRunLoop:NSRunLoop.currentRunLoop forMode:NSDefaultRunLoopMode];
        while (atomic_load(&linkOn)) {
            @autoreleasepool {
                [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode
                                       beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
            }
        }
        [link invalidate];
    }
    dispatch_semaphore_signal(linkEnded);
}

- (void)metalDisplayLink:(CAMetalDisplayLink *)link needsUpdate:(CAMetalDisplayLinkUpdate *)update {
    double now = CACurrentMediaTime();
    atomic_store(&linkBeat, (uint64_t)(now * 1e6));
    double target = update.targetPresentationTimestamp, step = target - linkNext;
    if (step > 1 / 250.0 && step < 1 / 25.0) linkRefresh = step;
    linkNext = target;
    if (!atomic_load(&linkOn) || atomic_load(&linkBusy) >= 2) return;
    Hv3Frame frame = {0};
    id<MTLTexture> cursor = nil;
    id owner = nil;
    id<MTLTexture> source = hv3_frame(&frame, &cursor, &owner);
    if (!source) return; // the next tick sees to that
    uint64_t had = frame.generation;
    os_unfair_lock_lock(&pathLock);
    double until = hv_latch_until(&latch, now, update.targetTimestamp, had != linkShown, frame.published);
    int first = hv_latch_takes_first(&latch);
    os_unfair_lock_unlock(&pathLock);
    while (now < until && atomic_load(&linkOn)) {
        dispatch_semaphore_wait(flipSignal, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((until - now) * 1e9)));
        atomic_store(&flipPosted, false); // before looking, so a flip after this signals again
        source = hv3_frame(&frame, &cursor, &owner);
        if (!source) return;
        if (first && frame.generation != had) break;
        now = CACurrentMediaTime();
    }
    if (frame.generation == linkShown || source.device != device) return;
    id<CAMetalDrawable> drawable = update.drawable;
    id<MTLCommandBuffer> cb = drawable ? [queue commandBuffer] : nil;
    if (!cb) return;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = drawable.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return;
    CGSize size = CGSizeMake(drawable.texture.width, drawable.texture.height);
    float to = (float)(size.width / size.height), from = (float)frame.width / frame.height, scale[2] = {1, 1};
    if (to > from) scale[0] = from / to;
    else scale[1] = to / from;
    [self encodeScanout:enc source:source frame:frame scale:scale cursor:cursor size:size];
    [enc endEncoding];
    testWindow(cb, source, frame);
    os_unfair_lock_lock(&lock);
    BOOL current = linkTarget == targetID && layer && hv3_has_frame() && !hv3_firmware_forced();
    os_unfair_lock_unlock(&lock);
    if (!current) return;
    BOOL newFlip = frame.flip != linkFlip;
    uint64_t skipped = newFlip && linkFlip && frame.flip > linkFlip ? frame.flip - linkFlip - 1 : 0;
    double published = frame.published, refresh = linkRefresh;
    os_unfair_lock_lock(&pathLock);
    if (newFlip) hv_latch_took(&latch, skipped);
    os_unfair_lock_unlock(&pathLock);
    atomic_fetch_add(&linkBusy, 1);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        __attribute__((objc_precise_lifetime)) id lease = owner;
        (void)lease;
        if (completed.status != MTLCommandBufferStatusCompleted)
            atomic_store_explicit(&self->failed, true, memory_order_release);
        atomic_fetch_sub(&self->linkBusy, 1);
    }];
    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
        double shown = presented.presentedTime;
        glink_stats_presented(shown, NO);
        if (newFlip) glink_stats_scanout(published, shown, skipped);
        os_unfair_lock_lock(&self->pathLock);
        hv_latch_shown(&self->latch, target, shown, refresh);
        if (newFlip) hv_path_report(&self->trial, HV_PATH_LINK, published, shown);
        [self publishPath];
        os_unfair_lock_unlock(&self->pathLock);
    }];
    [cb commit];
    [drawable present];
    glink_stats_submitted(0, NO);
    linkShown = frame.generation;
    linkFlip = frame.flip;
    atomic_fetch_add_explicit(&framesPresented, 1, memory_order_relaxed);
}
#endif

// All desktop blits and reads of the private texture are ordered on queue.
// A staging buffer belongs to a single frame until its completion handler
// releases that slot. If both slots are occupied, the next tick samples the
// newest state instead of adding another frame of latency.
- (BOOL)uploadDesktop:(id<MTLCommandBuffer>)cb slot:(unsigned)slot bytes:(uint64_t *)bytes {
    uint32_t w = damage.width, h = damage.height;
    if (!texture || texW != w || texH != h) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:w height:h mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        texture = [device newTextureWithDescriptor:td];
        if (!texture) return NO;
        texW = w;
        texH = h;
    }
    uint32_t pitch = (damage.stride + 255u) & ~255u;
    NSUInteger length = (NSUInteger)pitch * h;
    if (!upload[slot] || upload[slot].length != length)
        upload[slot] = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!upload[slot] || hv_fb_damage_copy(&damage, upload[slot].contents, pitch)) return NO;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (!blit) return NO;
    for (uint32_t i = 0; i < damage.count; i++) {
        HvFbBand b = damage.bands[i];
        [blit copyFromBuffer:upload[slot]
                sourceOffset:(NSUInteger)b.y * pitch
           sourceBytesPerRow:pitch
         sourceBytesPerImage:(NSUInteger)b.height * pitch
                  sourceSize:MTLSizeMake(w, b.height, 1)
                   toTexture:texture destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, b.y, 0)];
        *bytes += (uint64_t)b.height * damage.stride;
    }
    [blit endEncoding];
    return YES;
}

- (void)tick {
    @autoreleasepool {
#if HV_WDDM
        if (![self drawsHere]) return;
#endif
        unsigned busy = atomic_load_explicit(&inFlight, memory_order_acquire);
        if (busy == 3) {
#if HV_WDDM
            // The next completed frame retries, unless one just finished.
            atomic_store(&missed, true);
            busy = atomic_load(&inFlight);
#endif
            if (busy == 3) return;
        }
        unsigned slot = busy & 1u;
        unsigned mask = 1u << slot;
        if (atomic_exchange_explicit(&failed, false, memory_order_acquire)) {
            hv_fb_damage_invalidate(&damage);
            submittedID = 0;
        }
        os_unfair_lock_lock(&lock);
        CAMetalLayer *curLayer = layer;
        uint64_t target = targetID;
        if (!curLayer || !device || !pipeline || !queue) {
            os_unfair_lock_unlock(&lock);
            return;
        }
        CGSize size = curLayer.drawableSize;
        if (size.width < 4 || size.height < 4) {
            [self backOffWhenIdle];
            os_unfair_lock_unlock(&lock);
            return;
        }
        BOOL fill = [curLayer.contentsGravity isEqualToString:kCAGravityResize];
        BOOL resized = target != submittedID || !CGSizeEqualToSize(size, lastDrawableSize) || fill != lastFillsDisplay;
        uint32_t sequence = 0;
        BOOL firmware=NO, native=NO;
#if HV_WDDM
        firmware=hv3_firmware_forced();
        resized |= firmware!=wasFirmware;
        Hv3Frame frame={0};
        id<MTLTexture> cursor=nil;
        id owner=nil;
#endif
        id<MTLTexture> source = !firmware && glink_preview_enabled() ? glink_acquire(&sequence) : nil;
        if (source && (source.device != device || source.pixelFormat != MTLPixelFormatBGRA8Unorm)) source = nil;
        BOOL preview = source != nil;
#if HV_WDDM
        if (!firmware && !preview) {
            source=hv3_frame(&frame,&cursor,&owner);
            native=source && source.device==device;
        }
        if (!native && lastDesktopFrame) resized=YES;
#endif
        BOOL clearOnly = NO;
        uint64_t generation = 0;
        if (native) {
#if HV_WDDM
            if (!resized && frame.generation==lastDesktopFrame) {
                [self backOffWhenIdle];
                os_unfair_lock_unlock(&lock);
                return;
            }
            if (monitor && [self monitorIsFull]) {
                os_unfair_lock_unlock(&lock);
                return;
            }
            if (!resized && atomic_load_explicit(&linkRate,memory_order_relaxed) &&
                !atomic_exchange_explicit(&refreshAvailable,false,memory_order_acq_rel)) {
                os_unfair_lock_unlock(&lock);
                return;
            }
#endif
        } else if (preview) {
            // Keep a strong reference through encoding. A new session can
            // reuse sequence numbers, so compare the texture identity too.
            if (!resized && wasPreview && source == lastPreview && sequence == lastSequence) {
                [self backOffWhenIdle];
                os_unfair_lock_unlock(&lock);
                return;
            }
        } else {
            const uint8_t *px = NULL;
            uint32_t w = 0, h = 0, stride = 0;
            if (hv_fb_display_lock_frame(fb, &px, &w, &h, &stride, &generation) == 0) {
                if (firmware && fb->active && fb->fb_host) {
                    px=fb->fb_host; w=fb->width; h=fb->height; stride=fb->stride; generation=0;
                }
                BOOL same = texture && texW == w && texH == h && generation &&
                            lastFrameWasScanout && lastHash == generation && !damage.invalid && !damage.count;
                int changed = same ? 0 : hv_fb_damage_scan(&damage, px, w, h, stride, !texture);
                hv_fb_display_unlock_frame(fb);
                if (changed < 0) clearOnly = YES;
                else if (!changed && !resized && !wasPreview) {
                    // A generation bump alone does not mean pixels changed.
                    lastHash = generation;
                    lastFrameWasScanout = generation != 0;
                    [self backOffWhenIdle];
                    os_unfair_lock_unlock(&lock);
                    return;
                }
            } else clearOnly = YES;
            if (clearOnly && !wasPreview && !resized) {
                [self backOffWhenIdle];
                os_unfair_lock_unlock(&lock);
                return;
            }
        }
        os_unfair_lock_unlock(&lock);

#if HV_WDDM
        if (native && ![self prepareScanout]) {
            hv3_force_firmware(1);
            return;
        }
#endif
        // Drawable acquisition can stall while UIKit detaches or rotates
        // a layer. Hold neither framebuffer nor presenter lock while waiting.
        id<CAMetalDrawable> drawable = [curLayer nextDrawable];
        if (!drawable) return;
#if HV_WDDM
        // A stalled drawable must not force a stale frame out. Acquire the
        // latest texture and its lifetime token together after the wait.
        if (native) {
            source=hv3_frame(&frame,&cursor,&owner);
            if (!source || source.device!=device) return;
        }
#endif
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) return;
        uint64_t bytes = 0;
        if (!native && !preview && !clearOnly) {
            if (damage.count && ![self uploadDesktop:cb slot:slot bytes:&bytes]) {
                hv_fb_damage_invalidate(&damage);
                return;
            }
            source = texture;
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawable.texture;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return;
        if (source) {
            float dstAspect = (float)(size.width / size.height);
            float srcAspect = (float)source.width / (float)source.height;
#if HV_WDDM
            if (native) srcAspect=(float)frame.width/frame.height;
#endif
            float scale[2] = {1, 1};
            if (!fill) {
                if (dstAspect > srcAspect) scale[0] = srcAspect / dstAspect;
                else scale[1] = dstAspect / srcAspect;
            }
#if HV_WDDM
            if (native) {
                CGSize actual=CGSizeMake(drawable.texture.width, drawable.texture.height);
                [self encodeScanout:enc source:source frame:frame scale:scale cursor:cursor size:actual];
            } else
#endif
            {
                [enc setRenderPipelineState:pipeline];
                [enc setVertexBytes:scale length:sizeof(scale) atIndex:0];
                [enc setFragmentTexture:source atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            }
        }
        [enc endEncoding];
#if HV_WDDM
        if (native) testWindow(cb,source,frame);
#endif
        os_unfair_lock_lock(&lock);
        if (target != targetID ||
#if HV_WDDM
            (firmware != hv3_firmware_forced()) || (native && !hv3_has_frame()) ||
#endif
            (preview && (!glink_preview_enabled() || !glink_preview_available()))) {
            os_unfair_lock_unlock(&lock);
            return;
        }
#if HV_WDDM
        BOOL queues = native && monitor;
        uint64_t ticket = queues ? hv_frames_submit(&frames) : 0;
        CFTimeInterval submitted = CACurrentMediaTime();
#endif
        atomic_fetch_or_explicit(&inFlight, mask, memory_order_relaxed);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
#if HV_WDDM
            __attribute__((objc_precise_lifetime)) id lease=owner;
            (void)lease;
#endif
            if (completed.status != MTLCommandBufferStatusCompleted)
                atomic_store_explicit(&self->failed, true, memory_order_release);
            atomic_fetch_and(&self->inFlight, ~mask);
#if HV_WDDM
            if (atomic_exchange(&self->missed, false) && atomic_load(&self->direct)) [self requestTick];
#endif
        }];
#if HV_WDDM
        BOOL newFlip = native && frame.flip != lastFlip;
        uint64_t skipped = newFlip && lastFlip && frame.flip > lastFlip ? frame.flip - lastFlip - 1 : 0;
        double published = frame.published;
#endif
        [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
            glink_stats_presented(presented.presentedTime, preview);
#if HV_WDDM
            if (newFlip) glink_stats_scanout(published, presented.presentedTime, skipped);
            if (queues) [self monitorShowed:ticket submitted:submitted counted:presented.presentedTime > 0];
            if (queues && newFlip) [self path:HV_PATH_PUSH published:published shown:presented.presentedTime];
#endif
        }];
        [cb presentDrawable:drawable];
        [cb commit];
        glink_stats_submitted(bytes, preview);
        if (bytes) hv_fb_damage_commit(&damage);
        if (clearOnly) hv_fb_damage_invalidate(&damage);
        if (!native && !preview) {
            lastHash = generation;
            lastFrameWasScanout = generation != 0;
        }
#if HV_WDDM
        lastDesktopFrame=native ? frame.generation : 0;
        lastFlip=native ? frame.flip : 0;
        atomic_store_explicit(&idle, false, memory_order_release);
        wasFirmware=firmware;
#endif
        wasPreview = preview;
        lastPreview = preview ? source : nil;
        lastSequence = sequence;
        lastDrawableSize = size;
        lastFillsDisplay = fill;
        submittedID = target;
        lastFrameTime = CACurrentMediaTime();
        [self updateTimerRate:frameLimit];
        atomic_fetch_add_explicit(&framesPresented, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&lock);
    }
}
#else
static uint64_t quick_frame_hash(const uint8_t *px, uint32_t w, uint32_t h, uint32_t stride) {
    uint64_t hash = ((uint64_t)w << 32) ^ h ^ stride;
    uint32_t step_y = h > 128 ? h / 128 : 1;
    for (uint32_t y = 0; y < h; y += step_y) {
        const uint64_t *row = (const uint64_t *)(px + (size_t)y * stride);
        uint32_t qwords = (w * 4) / 8;
        uint32_t step_x = qwords > 64 ? qwords / 64 : 1;
        for (uint32_t x = 0; x < qwords; x += step_x) {
            hash = (hash ^ row[x]) * 0x9e3779b97f4a7c15ull;
        }
    }
    return hash ? hash : 1;
}

- (void)tick {
    @autoreleasepool {
        const uint8_t *px = NULL;
        uint32_t w = 0, h = 0, stride = 0;
        uint64_t generation = 0;

        os_unfair_lock_lock(&lock);
        CAMetalLayer *curLayer = layer;
        if (!curLayer || !device || !pipeline || !queue) {
            os_unfair_lock_unlock(&lock);
            return;
        }

        CGSize dsize = curLayer.drawableSize;
        if (dsize.width < 4 || dsize.height < 4) {
            [self backOffWhenIdle];
            os_unfair_lock_unlock(&lock);
            return;
        }

        if (hv_fb_display_lock_frame(fb, &px, &w, &h, &stride, &generation) != 0) {
            [self backOffWhenIdle];
            os_unfair_lock_unlock(&lock);
            return;
        }
        uint64_t hval = generation ? generation : quick_frame_hash(px, w, h, stride);
        BOOL fillsDisplay = [curLayer.contentsGravity isEqualToString:kCAGravityResize];
        BOOL sizeChanged = !CGSizeEqualToSize(dsize, lastDrawableSize);
        if (hval == lastHash && lastFrameWasScanout == (generation != 0) &&
            !sizeChanged && fillsDisplay == lastFillsDisplay && texW == w && texH == h) {
            hv_fb_display_unlock_frame(fb);
            [self backOffWhenIdle];
            os_unfair_lock_unlock(&lock);
            return;
        }

        if (!texture || texW != w || texH != h) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:w
                                                                                         height:h
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            texture = [device newTextureWithDescriptor:td];
            texW = w;
            texH = h;
        }

        [texture replaceRegion:MTLRegionMake2D(0, 0, w, h)
                   mipmapLevel:0
                     withBytes:px
                   bytesPerRow:stride];
        hv_fb_display_unlock_frame(fb);

        id<CAMetalDrawable> drawable = [curLayer nextDrawable];
        if (!drawable) {
            os_unfair_lock_unlock(&lock);
            return;
        }

        float dstAspect = (float)(dsize.width / dsize.height);
        float srcAspect = (float)w / (float)h;
        float scale[2] = {1.0f, 1.0f};
        if (!fillsDisplay) {
            if (dstAspect > srcAspect) {
                scale[0] = srcAspect / dstAspect;
            } else {
                scale[1] = dstAspect / srcAspect;
            }
        }

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawable.texture;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBytes:scale length:sizeof(scale) atIndex:0];
        [enc setFragmentTexture:texture atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb presentDrawable:drawable];
        [cb commit];

        lastHash = hval;
        lastFrameWasScanout = generation != 0;
        lastDrawableSize = dsize;
        lastFillsDisplay = fillsDisplay;
        lastFrameTime = CACurrentMediaTime();
        [self updateTimerRate:frameLimit];
        atomic_fetch_add_explicit(&framesPresented, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&lock);
    }
}

#endif
@end

static HvFbMetalPresenter *presenter(HvFbDisplay *fb, BOOL create) {
    if (!fb) return nil;
    pthread_mutex_lock(&fb->mu);
    HvFbMetalPresenter *p = (__bridge HvFbMetalPresenter *)fb->metal;
    if (!p && create) {
        p = [[HvFbMetalPresenter alloc] initWithDisplay:fb];
        fb->metal = (__bridge_retained void *)p;
    }
    pthread_mutex_unlock(&fb->mu);
    return p;
}

void hv_fb_metal_set_layer(HvFbDisplay *fb, void *ca_metal_layer, unsigned frame_limit) {
    HvFbMetalPresenter *p = presenter(fb, ca_metal_layer != NULL);
    [p setTargetLayer:(__bridge CAMetalLayer *)ca_metal_layer frameLimit:frame_limit];
}

void hv_fb_metal_set_frame_limit(HvFbDisplay *fb, unsigned frame_limit) {
    [presenter(fb, NO) setFrameLimit:frame_limit];
}

void hv_fb_metal_wake(HvFbDisplay *fb) {
#if TARGET_OS_IPHONE && HV_WDDM
    HvFbMetalPresenter *p = presenter(fb, NO);
    if (p && atomic_load(&p->linkOn)) {
        if (!atomic_exchange(&p->flipPosted, true)) dispatch_semaphore_signal(p->flipSignal);
        return;
    }
    if (p && (atomic_load_explicit(&p->direct, memory_order_acquire) ||
             atomic_load_explicit(&p->idle, memory_order_acquire) ||
             (atomic_load_explicit(&p->linkRate,memory_order_relaxed) &&
              atomic_load_explicit(&p->refreshAvailable,memory_order_acquire))))
        [p requestTick];
#else
    (void)fb;
#endif
}

uint64_t hv_fb_metal_frames(HvFbDisplay *fb) {
    HvFbMetalPresenter *p = presenter(fb, NO);
    return p ? atomic_load_explicit(&p->framesPresented, memory_order_relaxed) : 0;
}

int hv_fb_save_png(HvFbDisplay *fb, const char *path) {
    if (!fb || !path) return -1;
    const uint8_t *px = NULL;
    uint32_t w = 0, h = 0, stride = 0;
    if (hv_fb_display_lock_frame(fb, &px, &w, &h, &stride, NULL) != 0) return -1;

    @autoreleasepool {
        size_t total = (size_t)stride * h;
        uint8_t *copy = malloc(total);
        if (copy) memcpy(copy, px, total);
        hv_fb_display_unlock_frame(fb);
        if (!copy) return -1;
        /* Ensure alpha byte is 0xff (XRGB8888 leaves X=0x00) */
        for (uint32_t y = 0; y < h; y++) {
            uint8_t *row = copy + (size_t)y * stride;
            for (uint32_t x = 0; x < w; x++) row[x * 4 + 3] = 0xff;
        }

        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, copy, total, NULL);
        CGBitmapInfo bmi = kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst;
        CGImageRef img = CGImageCreate(w, h, 8, 32, stride, cs, bmi, prov, NULL, false, kCGRenderingIntentDefault);
        int rc = -1;
        if (img) {
            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
            CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, NULL);
            if (dst) {
                CGImageDestinationAddImage(dst, img, NULL);
                if (CGImageDestinationFinalize(dst)) rc = 0;
                CFRelease(dst);
            }
            CGImageRelease(img);
        }
        CGDataProviderRelease(prov);
        CGColorSpaceRelease(cs);
        free(copy);
        return rc;
    }
}
