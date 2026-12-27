/* SPDX-License-Identifier: GPL-2.0-or-later */
#import "winios_bridge.h"
#include "gpu_stats.h"
#include "gpu3d.h"
#include "gpu3d_display.h"
#include "virtio_gpu.h"
#include "frame_path.h"
#include "frame_queue.h"

#include "hvsparse.h"
#include "share.h"
#include "winios_jit.h"
#include "winvm.h"
#import "WinDockInput.h"
#if TARGET_OS_IPHONE
#include "gpu_link.h"
#endif

#import <AVFoundation/AVFoundation.h>
#import <GameController/GameController.h>
#import <Metal/Metal.h>
#import <UIKit/UIKit.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

static WinIOSBridge *s_shared_bridge = nil;

// The Xcode 26 SDK predates the public iOS 27 scene accessory APIs. Resolve
// those methods only on supported UIKit runtimes. Newer SDKs use Swift.
@protocol WinExternalFactory
+ (instancetype)externalNonInteractiveSceneAccessoryWithConfiguration:(UISceneConfiguration *)configuration;
@end
@protocol WinExternalPresenter
- (id)registerSceneAccessory:(id)accessory;
- (void)unregisterSceneAccessory:(id)registration;
@end

id win_register_external(id controller, id configuration) {
    if (@available(iOS 27, *)) {
        Class factory=NSClassFromString(@"UISceneAccessory");
        if (![factory respondsToSelector:@selector(externalNonInteractiveSceneAccessoryWithConfiguration:)] ||
            ![controller respondsToSelector:@selector(registerSceneAccessory:)]) return nil;
        id accessory=[(Class<WinExternalFactory>)factory externalNonInteractiveSceneAccessoryWithConfiguration:configuration];
        if (accessory) return [(id<WinExternalPresenter>)controller registerSceneAccessory:accessory];
    }
    return nil;
}

void win_unregister_external(id controller, id registration) {
    if (@available(iOS 27, *)) {
        if (registration && [controller respondsToSelector:@selector(unregisterSceneAccessory:)])
            [(id<WinExternalPresenter>)controller unregisterSceneAccessory:registration];
    }
}
static _Atomic int high_refresh_3d;
static _Atomic uint32_t active_output_size;

@interface WinIOSBridge () {
    BOOL _vmRunning;
    BOOL _wddmRequested;
    BOOL _rendererLog;
    double _rendererLogTime;
    BOOL _unpacking;
    double _unpackProgress;
    NSString *_vmStatus;
    dispatch_queue_t _diagQueue;
    dispatch_source_t _diagTimer;
    CFAbsoluteTime _bootStartTime;
    uint64_t _configuredRamMB;
    int _configuredCPUs;
    CAMetalLayer *__weak _pendingLayer;
    CAMetalLayer *__weak _externalLayer;
    _Atomic BOOL _displaySuspended;
    GCController *_gameController;
    NSArray<NSNumber *> *_controllerButtons;
    float _controllerDeadZone;
    uint64_t _diagTickCount;
    uint32_t _lastRequestedMode;
    unsigned _resolutionAttempts;
    double _nextModeNotify;
    GLDisplayStats _dockBase, _dockPrev;
    double _dockTime;
    uint64_t _dockPeakTenths;
    uint64_t _lastMachTicks;
    uint64_t _lastWfiTicks;
    double _lastWfiIdlePct;

    os_unfair_lock _metricsLock;
    CGSize _screenSizePts;
    CGFloat _screenScale;
    NSInteger _hingeStatus;
    double _hingeAngleDegrees;
}
- (void)handleVMExitWithReason:(NSString *)reason;
- (void)updateUnpackProgress:(double)frac;
- (void)startDiagTimer;
- (void)stopDiagTimer;
- (void)sendGamepadState:(nullable GCExtendedGamepad *)gamepad;
- (void)onGameControllersChanged:(nullable NSNotification *)note;
@end

static void vm_exit_trampoline(int reason) {
    NSString *r = [NSString stringWithUTF8String:hv_winvm_reason_name(reason)];
    dispatch_async(dispatch_get_main_queue(), ^{
        [s_shared_bridge handleVMExitWithReason:r];
    });
}

static NSString *performance_profile(void) {
    return [[NSUserDefaults standardUserDefaults] stringForKey:@"windows.vm.performanceProfile"] ?: @"balanced";
}

static unsigned guest_cpu_count(NSString *profile) {
    if ([profile isEqualToString:@"cooler"]) return 2;
    if ([profile isEqualToString:@"faster5"]) return 5;
    if ([profile isEqualToString:@"faster6"]) return 6;
    return 4;
}

static unsigned display_frame_limit(NSProcessInfoThermalState state, BOOL lowPowerMode) {
    if ([NSUserDefaults.standardUserDefaults boolForKey:@"windows.fixed60"]) return 60;
    /* On a monitor a lower rate is felt directly as mouse lag. */
    if (atomic_load_explicit(&active_output_size, memory_order_relaxed))
        return state == NSProcessInfoThermalStateCritical ? 30 : 60;
    NSString *profile = performance_profile();
    BOOL cooler = [profile isEqualToString:@"cooler"];
    BOOL faster = [profile isEqualToString:@"faster"] || [profile isEqualToString:@"faster5"] ||
                  [profile isEqualToString:@"faster6"];
    switch (state) {
        case NSProcessInfoThermalStateNominal:
            if (lowPowerMode || cooler) return 30;
            if (!faster) return 45;
            return atomic_load_explicit(&high_refresh_3d, memory_order_relaxed) ? 120 : 60;
        case NSProcessInfoThermalStateFair: return lowPowerMode || cooler ? 30 : faster ? 45 : 35;
        case NSProcessInfoThermalStateSerious: return 30;
        case NSProcessInfoThermalStateCritical: return 15;
        default: return 30;
    }
}

typedef struct UnpackCtx {
    __unsafe_unretained WinIOSBridge *bridge;
    CFAbsoluteTime lastUpdate;
} UnpackCtx;

static void unpack_progress_cb(uint64_t done, uint64_t total, void *opaque) {
    UnpackCtx *ctx = (UnpackCtx *)opaque;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (done < total && now - ctx->lastUpdate < 0.2) return;
    ctx->lastUpdate = now;
    double frac = total ? (double)done / (double)total : 0.0;
    WinIOSBridge *b = ctx->bridge;
    dispatch_async(dispatch_get_main_queue(), ^{
        [b updateUnpackProgress:frac];
    });
}

@implementation WinIOSBridge

+ (WinIOSBridge *)shared {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        s_shared_bridge = [[WinIOSBridge alloc] init];
    });
    return s_shared_bridge;
}

- (instancetype)init {
    if ((self = [super init])) {
        _vmStatus = @"Idle";
        atomic_init(&_displaySuspended, NO);
        _metricsLock = OS_UNFAIR_LOCK_INIT;
        _screenSizePts = CGSizeZero;
        _screenScale = 3.0;
        _hingeStatus = 0;
        _hingeAngleDegrees = -1.0;
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        BOOL safariDefault = ([ud objectForKey:@"winios.safariOAuthV2"] == nil) ? YES : [ud boolForKey:@"winios.safariOAuthV2"];
        hv_share_set_url_handler_enabled(safariDefault ? 1 : 0);
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        _diagQueue = dispatch_queue_create("me.ammaar.windowsios.diag", attr);
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:self selector:@selector(onAppBackgroundOrTerminate:) name:UIApplicationDidEnterBackgroundNotification object:nil];
        [nc addObserver:self selector:@selector(onAppBackgroundOrTerminate:) name:UIApplicationWillTerminateNotification object:nil];
        [nc addObserver:self selector:@selector(onAppBecameActive:) name:UIApplicationDidBecomeActiveNotification object:nil];
        [nc addObserver:self selector:@selector(onPowerStateChanged:) name:NSProcessInfoThermalStateDidChangeNotification object:nil];
        [nc addObserver:self selector:@selector(onPowerStateChanged:) name:NSProcessInfoPowerStateDidChangeNotification object:nil];
        [nc addObserver:self selector:@selector(onAudioInterruption:) name:AVAudioSessionInterruptionNotification object:nil];
        [nc addObserver:self selector:@selector(onGameControllersChanged:) name:GCControllerDidConnectNotification object:nil];
        [nc addObserver:self selector:@selector(onGameControllersChanged:) name:GCControllerDidDisconnectNotification object:nil];
        [self onPowerStateChanged:nil];
        [self onGameControllersChanged:nil];
    }
    return self;
}

- (void)configureAudioSessionAndMicPermission {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    AVAudioSessionCategoryOptions opts = AVAudioSessionCategoryOptionDefaultToSpeaker |
                                         AVAudioSessionCategoryOptionAllowBluetooth |
                                         AVAudioSessionCategoryOptionAllowBluetoothA2DP |
                                         AVAudioSessionCategoryOptionMixWithOthers;
    NSError *err = nil;
    if (![session setCategory:AVAudioSessionCategoryPlayAndRecord mode:AVAudioSessionModeDefault options:opts error:&err]) {
        /* Fallback to Playback if PlayAndRecord temporarily rejected before permission */
        [session setCategory:AVAudioSessionCategoryPlayback withOptions:AVAudioSessionCategoryOptionMixWithOthers error:nil];
    }
    [session setPreferredSampleRate:48000.0 error:nil];
    [session setPreferredIOBufferDuration:0.010 error:nil];
    [session setActive:YES error:nil];

    if (@available(iOS 17.0, *)) {
        [AVAudioApplication requestRecordPermissionWithCompletionHandler:^(BOOL granted) {
            if (granted) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    AVAudioSession *s = [AVAudioSession sharedInstance];
                    [s setCategory:AVAudioSessionCategoryPlayAndRecord mode:AVAudioSessionModeDefault options:opts error:nil];
                    [s setActive:YES error:nil];
                });
            }
        }];
    }
}

- (void)onAudioInterruption:(NSNotification *)note {
    NSNumber *typeNum = note.userInfo[AVAudioSessionInterruptionTypeKey];
    if (typeNum && typeNum.unsignedIntegerValue == AVAudioSessionInterruptionTypeEnded) {
        [[AVAudioSession sharedInstance] setActive:YES error:nil];
    }
}

- (void)onAppBackgroundOrTerminate:(NSNotification *)note {
    (void)note;
    _displaySuspended = YES;
    if (_vmRunning) {
#if TARGET_OS_IPHONE
        glink_set_active(0);
#endif
        if (_gameController) {
            const HvGamepadState neutral = {.hat = HV_GAMEPAD_CENTERED_HAT};
            hv_winvm_gamepad(&neutral);
        }
        hv_winvm_set_display_layer(NULL);
        dispatch_async(_diagQueue, ^{
            hv_winvm_flush_disks();
        });
    }
}

- (void)onAppBecameActive:(NSNotification *)note {
    (void)note;
    [self onPowerStateChanged:nil];
    if (_displaySuspended) {
        _displaySuspended = NO;
        [self bindMetalLayer:_pendingLayer];
    }
#if TARGET_OS_IPHONE
    if (_vmRunning) glink_set_active(1);
#endif
    [self onGameControllersChanged:nil];
}

- (void)refreshFrameLimit { [self onPowerStateChanged:nil]; }

- (void)onPowerStateChanged:(nullable NSNotification *)note {
    (void)note;
    NSProcessInfo *process = [NSProcessInfo processInfo];
    hv_winvm_set_display_frame_limit(display_frame_limit(process.thermalState, process.lowPowerModeEnabled));
}

- (void)notifyChanged {
    if ([NSThread isMainThread]) {
        if (self.onStateChanged) self.onStateChanged();
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.onStateChanged) self.onStateChanged();
        });
    }
}

- (void)updateScreenSize:(CGSize)size scale:(CGFloat)scale {
    os_unfair_lock_lock(&_metricsLock);
    _screenSizePts = size;
    if (scale > 0.0) _screenScale = scale;
    os_unfair_lock_unlock(&_metricsLock);
}

- (void)updateHingeStatus:(NSInteger)status angleDegrees:(double)angleDegrees {
    os_unfair_lock_lock(&_metricsLock);
    _hingeStatus = status;
    _hingeAngleDegrees = angleDegrees;
    os_unfair_lock_unlock(&_metricsLock);
}

- (void)installTrapGuard {
    winios_jit_install_trap_handler();
    [[UIApplication sharedApplication] setIdleTimerDisabled:YES];
    [self configureAudioSessionAndMicPermission];
    UIScreen *mainScreen = [UIScreen mainScreen];
    [self updateScreenSize:mainScreen.bounds.size scale:mainScreen.scale];
    [self notifyChanged];
}

- (BOOL)tryAcquireJIT:(BOOL)detachAfter {
    NSUserDefaults *prefs=NSUserDefaults.standardUserDefaults;
    NSString *selected=[prefs stringForKey:@"windows.vm.machineID"];
    BOOL trial=[selected isEqualToString:[prefs stringForKey:@"windows.displayTrial"]];
    if (trial && [selected isEqualToString:[prefs stringForKey:@"windows.interrupted3D"]])
        [prefs setBool:NO forKey:@"windows.ramTrial"];
    winios_set_ram_trial(trial && [prefs boolForKey:@"windows.ramTrial"]);
    BOOL largerCache = [[NSUserDefaults standardUserDefaults] boolForKey:@"windows.vm.largeTranslationCache"];
    size_t bytes = largerCache ? WINIOS_JIT_LARGE_BYTES : WINIOS_JIT_DEFAULT_BYTES;
    BOOL ok = winios_jit_acquire(bytes, detachAfter);
    if (!ok && largerCache && winios_jit_is_debugger_attached()) {
        ok = winios_jit_acquire(WINIOS_JIT_DEFAULT_BYTES, detachAfter);
    }
    dispatch_async(_diagQueue, ^{
        [self writeDiagnosticsSnapshot];
    });
    [self notifyChanged];
    return ok;
}

- (BOOL)isJITLive {
    return winios_jit_is_live();
}

- (NSUInteger)translationCacheMiB {
    return self.isJITLive ? winios_jit_mapping().size >> 20 : 0;
}

- (BOOL)isDebuggerAttached {
    return winios_jit_is_debugger_attached();
}

- (BOOL)isVMRunning {
    return _vmRunning;
}

- (BOOL)isUnpacking {
    return _unpacking;
}

- (double)unpackProgress {
    return _unpackProgress;
}

- (NSString *)jitStatusText {
    return [NSString stringWithUTF8String:winios_jit_status_text()];
}

- (NSString *)vmStatusText {
    return _vmStatus;
}

- (NSInteger)wddmStatus {
    if (!_vmRunning || !_wddmRequested) return 0;
    int status = hv_winvm_wddm_stats(NULL, NULL, NULL);
    return status > 0 ? status : -1;
}

- (uint32_t)framebufferWidth {
    uint32_t w = 0, h = 0;
    if (_vmRunning && hv_winvm_display_size(&w, &h) == 0) return w;
    return 0;
}

- (uint32_t)framebufferHeight {
    uint32_t w = 0, h = 0;
    if (_vmRunning && hv_winvm_display_size(&w, &h) == 0) return h;
    return 0;
}

- (uint32_t)monitorWidth { return atomic_load(&active_output_size) >> 16; }
- (uint32_t)monitorHeight { return atomic_load(&active_output_size) & 0xffffu; }

- (uint64_t)presentedFrames {
    return _vmRunning ? hv_winvm_display_frames() : 0;
}

- (uint64_t)availableMemoryMB {
    return (uint64_t)(winios_available_memory_bytes() >> 20);
}

- (uint64_t)appMemoryFootprintBytes {
    task_vm_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    kern_return_t result = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
    return result == KERN_SUCCESS && count >= TASK_VM_INFO_REV1_COUNT ? info.phys_footprint : 0;
}

- (BOOL)usbKeyboardReady {
    if (!_vmRunning) return NO;
    int kr = 0;
    hv_winvm_usb_stats(&kr, NULL, NULL);
    return kr != 0;
}

- (BOOL)usbTabletReady {
    if (!_vmRunning) return NO;
    int tr = 0;
    hv_winvm_usb_stats(NULL, &tr, NULL);
    return tr != 0;
}

- (BOOL)usbMouseReady { return _vmRunning && hv_winvm_mouse_ready(); }

- (uint64_t)usbMouseReports {
    uint64_t totals[4]={0};
    if (_vmRunning) hv_winvm_input_times(totals);
    return totals[0];
}

- (NSString *)dockReport {
    uint64_t totals[4]={0};
    if (_vmRunning) hv_winvm_input_times(totals);
    uint32_t mode=atomic_load(&active_output_size);
    NSString *output=mode ? [NSString stringWithFormat:@"%u × %u",mode>>16,mode&65535] : @"Phone or system mirror";
    NSString *delay=totals[1] ? [NSString stringWithFormat:@"%.2f ms average",totals[2]/(1000.0*totals[1])] : @"No samples";
    return [NSString stringWithFormat:@"Windows  %u × %u\nOutput  %@\nMode notices / replies  %u / %u\nUSB keyboard  %@\nUSB mouse  %@\nMouse reports  %llu\nUSB queue  %@",
        self.framebufferWidth,self.framebufferHeight,output,hv_virtio_gpu_mode_events(),hv_virtio_gpu_mode_acks(),self.usbKeyboardReady ? @"Ready" : @"Waiting",
        self.usbMouseReady ? @"Ready" : @"Waiting",totals[0],delay];
}

- (uint64_t)usbEventsDelivered {
    if (!_vmRunning) return 0;
    uint64_t d = 0;
    hv_winvm_usb_stats(NULL, NULL, &d);
    return d;
}

- (NSString *)documentsPath {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: NSTemporaryDirectory();
}

- (NSString *)machineDirectory {
    NSString *docs = [self documentsPath];
    NSString *selection = [[NSUserDefaults standardUserDefaults] stringForKey:@"windows.vm.machineID"];
    if (selection && [[NSUUID alloc] initWithUUIDString:selection]) {
        return [[docs stringByAppendingPathComponent:@"Machines"] stringByAppendingPathComponent:selection];
    }
    NSString *win11Dir = [docs stringByAppendingPathComponent:@"Machines/Win11"];
    NSFileManager *fm = [NSFileManager defaultManager];
    if ([fm fileExistsAtPath:[win11Dir stringByAppendingPathComponent:@"code.fd"]]) {
        return win11Dir;
    }
    if ([fm fileExistsAtPath:[docs stringByAppendingPathComponent:@"code.fd"]]) {
        return docs;
    }
    [fm createDirectoryAtPath:win11Dir withIntermediateDirectories:YES attributes:nil error:nil];
    return win11Dir;
}

- (BOOL)hasRawDiskImageAt:(NSString *)dir {
    NSString *raw = [dir stringByAppendingPathComponent:@"windows11.img"];
    NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:raw error:nil];
    return attrs && [attrs fileSize] >= (64ull << 20);
}

- (BOOL)needsSparseUnpack {
    NSString *dir = [self machineDirectory];
    if ([self hasRawDiskImageAt:dir]) return NO;
    NSString *sparse = [dir stringByAppendingPathComponent:@"windows11.hvsparse"];
    return [[NSFileManager defaultManager] fileExistsAtPath:sparse];
}

- (BOOL)hasProvisionedMachine {
    NSString *dir = [self machineDirectory];
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"code.fd"]]) return NO;
    if (![fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"vars.fd"]]) return NO;
    return [self hasRawDiskImageAt:dir] || [self needsSparseUnpack];
}

- (void)updateUnpackProgress:(double)frac {
    _unpackProgress = frac;
    _vmStatus = [NSString stringWithFormat:@"Unpacking Windows 11 NVMe image (%.0f%%)...", frac * 100.0];
    dispatch_async(_diagQueue, ^{
        [self writeDiagnosticsSnapshot];
    });
    [self notifyChanged];
}

- (BOOL)hasExternalDisplay {
    return _externalLayer != nil;
}

- (BOOL)usesExternalDisplay {
    return ![[NSUserDefaults standardUserDefaults] boolForKey:@"windows.session.keepsDisplayOnDevice"];
}

- (void)setUsesExternalDisplay:(BOOL)enabled {
    [[NSUserDefaults standardUserDefaults] setBool:!enabled forKey:@"windows.session.keepsDisplayOnDevice"];
    [self applyDisplayLayer];
    [self notifyChanged];
}

- (CAMetalLayer *)activeDisplayLayer {
    return (self.usesExternalDisplay ? _externalLayer : nil) ?: _pendingLayer;
}

- (void)requestMonitorMode {
    if (_vmRunning && _wddmRequested && atomic_load(&active_output_size)) hv_virtio_gpu_retry_output();
}

- (void)applyDisplayLayer {
    CGSize size = _externalLayer && self.usesExternalDisplay ? _externalLayer.drawableSize : CGSizeZero;
    unsigned w = (unsigned)size.width, h = (unsigned)size.height;
    uint32_t mode = (w<<16) | h;
    if (atomic_exchange(&active_output_size,mode)!=mode) {
        hv_virtio_gpu_set_output(w,h);
        [self onPowerStateChanged:nil];
    }
    if (_vmRunning && !_displaySuspended) {
        hv_winvm_set_display_layer((__bridge void *)[self activeDisplayLayer]);
    }
}

- (void)bindMetalLayer:(nullable CAMetalLayer *)layer {
    _pendingLayer = layer;
    [self applyDisplayLayer];
}

- (void)bindExternalMetalLayer:(CAMetalLayer *)layer {
    _externalLayer = layer;
    [self applyDisplayLayer];
    [self notifyChanged];
}

- (void)unbindExternalMetalLayerIfCurrent:(CAMetalLayer *)layer {
    if (_externalLayer != layer) return;
    _externalLayer = nil;
    [self applyDisplayLayer];
    [self notifyChanged];
}

- (void)unbindMetalLayerIfCurrent:(CAMetalLayer *)layer {
    if (_pendingLayer == layer) {
        [self bindMetalLayer:nil];
    }
}

- (void)prepareAndStartWithLayer:(nullable CAMetalLayer *)layer {
    if (layer) _pendingLayer = layer;
    if (_vmRunning || _unpacking) return;

    if (!self.isJITLive) {
        [self tryAcquireJIT:YES];
        if (!self.isJITLive) {
            _vmStatus = @"Waiting for TXM JIT (attach StikDebug or launch_on_duo.sh)";
            dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
            [self notifyChanged];
            return;
        }
    }

    if (![self hasProvisionedMachine]) {
        _vmStatus = @"Import the Windows disk and firmware for the selected machine";
        dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
        [self notifyChanged];
        return;
    }

    NSString *dir = [self machineDirectory];
    if ([self needsSparseUnpack]) {
        _unpacking = YES;
        _unpackProgress = 0.0;
        _vmStatus = @"Unpacking Windows 11 NVMe image (0%)...";
        dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
        [self notifyChanged];

        NSString *src = [dir stringByAppendingPathComponent:@"windows11.hvsparse"];
        NSString *dst = [dir stringByAppendingPathComponent:@"windows11.img"];
        NSString *tmpDst = [dir stringByAppendingPathComponent:@"windows11.img.unpacking"];

        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            unlink(tmpDst.fileSystemRepresentation);
            unlink(dst.fileSystemRepresentation);
            UnpackCtx ctx = {.bridge = self, .lastUpdate = 0};
            int rc = hv_sparse_unpack(src.fileSystemRepresentation, tmpDst.fileSystemRepresentation, unpack_progress_cb, &ctx);
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_unpacking = NO;
                if (rc == 0) {
                    unlink(dst.fileSystemRepresentation);
                    rename(tmpDst.fileSystemRepresentation, dst.fileSystemRepresentation);
                    unlink(src.fileSystemRepresentation);
                    self->_unpackProgress = 1.0;
                    [self startConfiguredVMInDirectory:dir];
                } else {
                    unlink(tmpDst.fileSystemRepresentation);
                    self->_vmStatus = @"Error: failed to unpack windows11.hvsparse";
                    dispatch_async(self->_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
                    [self notifyChanged];
                }
            });
        });
        return;
    }

    [self startConfiguredVMInDirectory:dir];
}

- (void)startConfiguredVMInDirectory:(NSString *)dir {
    if (_vmRunning) return;
    [self configureAudioSessionAndMicPermission];

    WinIosDualMapping jit = winios_jit_mapping();
    if (!jit.rx_addr || !jit.rw_addr) {
        _vmStatus = @"Error: JIT region missing";
        [self notifyChanged];
        return;
    }

    NSString *ramBacking = [NSTemporaryDirectory() stringByAppendingPathComponent:@"win11_guest_ram.bin"];
    setenv("HV_RAM_FILE", ramBacking.fileSystemRepresentation, 1);

    uint64_t preallocBytes = 0;
    void *preallocRam = winios_jit_guest_ram(&preallocBytes);
    uint64_t ramMB = 3072;
    if (preallocRam && preallocBytes >= (1024ull << 20)) {
        ramMB = preallocBytes >> 20;
        NSUserDefaults *settings=NSUserDefaults.standardUserDefaults;
        if (ramMB>4608 && (![settings boolForKey:@"windows.ramTrial"] ||
            ![[settings stringForKey:@"windows.vm.machineID"] isEqualToString:[settings stringForKey:@"windows.displayTrial"]]))
            ramMB=4608;
    } else {
        uint64_t availMB = [self availableMemoryMB];
        if (availMB >= 5000) ramMB = 4096;
        else if (availMB >= 4200) ramMB = 3584;
        else if (availMB < 3400 && availMB > 1800) ramMB = (availMB - 768) & ~127ull;
        else if (availMB <= 1800) ramMB = 2048;
    }

    NSString *sharedDir = [[self documentsPath] stringByAppendingPathComponent:@"Shared"];
    [[NSFileManager defaultManager] createDirectoryAtPath:sharedDir withIntermediateDirectories:YES attributes:nil error:nil];
    /* Keep AF_UNIX sun_path well under Darwin's 104-byte limit (~82 bytes vs 106 bytes) */
    NSString *rawTmp = [NSTemporaryDirectory() stringByReplacingOccurrencesOfString:@"/private/var/" withString:@"/var/"];
    /* The shared-folder listener owns this socket and survives guest shutdown. */
    NSString *shareSock = [rawTmp stringByAppendingPathComponent:@"s"];

    NSString *codePath = [dir stringByAppendingPathComponent:@"code.fd"];
    NSString *varsPath = [dir stringByAppendingPathComponent:@"vars.fd"];
    NSString *diskPath = [dir stringByAppendingPathComponent:@"windows11.img"];
    NSString *machineID = dir.lastPathComponent;
    NSString *displayKey = [[NSUUID alloc] initWithUUIDString:machineID] ?
        [@"windows.vm.virtualDisplay." stringByAppendingString:machineID] : @"windows.vm.virtualDisplay";
    BOOL virtualDisplay = [[NSUserDefaults standardUserDefaults] boolForKey:displayKey];
    /* Apply the opt-in only at boot. Reset the environment explicitly so
       a prior VM's selected adapter cannot leak into another session. */
    _wddmRequested = virtualDisplay && [NSUserDefaults.standardUserDefaults boolForKey:@"windows.experimental3D"];
    /* The guest reads the monitor timing at boot. A thermal or power
       change later can still lower the iOS presentation rate immediately. */
    atomic_store(&high_refresh_3d, 0);
    NSProcessInfo *power = NSProcessInfo.processInfo;
    BOOL fastDisplay = _wddmRequested &&
        ![NSUserDefaults.standardUserDefaults boolForKey:@"windows.fixed60"] &&
        [NSUserDefaults.standardUserDefaults boolForKey:@"windows.highRefresh3D"] &&
        display_frame_limit(power.thermalState, power.lowPowerModeEnabled) == 60 &&
        UIScreen.mainScreen.maximumFramesPerSecond >= 120 &&
        !(self.usesExternalDisplay && _externalLayer);
    if (setenv("HV_WINDOWS_3D", _wddmRequested ? "1" : "0", 1) != 0 ||
        setenv("HV_COMPACT_JIT_METADATA", _wddmRequested ? "1" : "0", 1) != 0 ||
        setenv("HV_WINDOWS_3D_HZ", fastDisplay ? "120" : "60", 1) != 0) {
        _vmStatus = @"Unable to configure the virtual display. Restart Windows iOS.";
        dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
        [self notifyChanged];
        return;
    }

    if (_wddmRequested) [self openRendererLog];

    _configuredRamMB = ramMB;
    _configuredCPUs = guest_cpu_count(performance_profile());
    [self onPowerStateChanged:nil];

    HvWinVmConfig cfg = {
        .code_fd = codePath.fileSystemRepresentation,
        .vars_fd = varsPath.fileSystemRepresentation,
        .disk0 = diskPath.fileSystemRepresentation,
        .disk1 = NULL,
        .share_dir = sharedDir.fileSystemRepresentation,
        .share_sock = shareSock.fileSystemRepresentation,
        .ncpus = _configuredCPUs,
        .ram_mb = _configuredRamMB,
        .jit_bytes = jit.size,
        .jit_rx = jit.rx_addr,
        .jit_rw = jit.rw_addr,
        .prealloc_ram = preallocRam,
        .no_net = 0,
        .enable_sound = 1,
        .enable_virtual_display = virtualDisplay,
        .log = 0,
        .stats_interval = 0,
    };

    char err[256] = {0};
    if (hv_winvm_create(&cfg, err, sizeof err) != 0) {
        _vmStatus = [NSString stringWithFormat:@"VM create failed: %s", err];
        dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
        [self notifyChanged];
        return;
    }

    if (fastDisplay && hv_winvm_wddm_stats(NULL,NULL,NULL) > 0) {
        atomic_store(&high_refresh_3d, 1);
        [self onPowerStateChanged:nil];
    }
    if (_wddmRequested) {
        NSString *current = [NSUserDefaults.standardUserDefaults stringForKey:@"windows.vm.machineID"] ?: @"Win11";
        [NSUserDefaults.standardUserDefaults setObject:current forKey:@"windows.interrupted3D"];
    }
    CAMetalLayer *layer = [self activeDisplayLayer];
    if (layer && !_displaySuspended) {
        hv_winvm_set_display_layer((__bridge void *)layer);
    }

    _vmRunning = YES;
#if TARGET_OS_IPHONE
    glink_set_active(!_displaySuspended && UIApplication.sharedApplication.applicationState == UIApplicationStateActive);
#endif
    [self sendGamepadState:_gameController.extendedGamepad];
    _bootStartTime = CFAbsoluteTimeGetCurrent();
    _diagTickCount = 0;
    _lastMachTicks = mach_absolute_time();
    _lastWfiTicks = 0;
    _lastWfiIdlePct = 0.0;
    _vmStatus = [NSString stringWithFormat:@"Running Windows 11 ARM64 (%d vCPUs, %llu MB RAM)", _configuredCPUs, _configuredRamMB];
    if (_wddmRequested) {
        NSInteger status = self.wddmStatus;
        NSString *renderer = status == 3 ? @"Direct3D and Vulkan host ready" :
                             status == 1 ? @"Direct3D host ready" : @"3D unavailable, using firmware display";
        _vmStatus = [_vmStatus stringByAppendingFormat:@" · %@", renderer];
    }
    [[UIApplication sharedApplication] setIdleTimerDisabled:YES];

    hv_winvm_start(1, vm_exit_trampoline);

    [self startDiagTimer];
    dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
    [self notifyChanged];
}

- (void)startDiagTimer {
    [self stopDiagTimer];
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _diagQueue);
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1 * NSEC_PER_SEC)),
                              2ull * NSEC_PER_SEC,
                              250ull * NSEC_PER_MSEC);
    __weak typeof(self) weakSelf = self;
    dispatch_source_set_event_handler(timer, ^{
        typeof(self) strongSelf = weakSelf;
        if (!strongSelf) return;
        [strongSelf onDiagTickBackground];
    });
    _diagTimer = timer;
    dispatch_resume(timer);
}

- (void)stopDiagTimer {
    if (_diagTimer) {
        dispatch_source_cancel(_diagTimer);
        _diagTimer = nil;
    }
}

- (void)onDiagTickBackground {
    uint64_t tick = _diagTickCount++;
    [self writeDiagnosticsSnapshot];
    // Keep UI notifications and costly work on the original 5s, 13s, ... schedule.
    if ((tick % 4u) != 2u) return;
    uint64_t diagTick = 1u + tick / 4u;
    if (_vmRunning) {
        if ((diagTick % 4u) == 0u) {
            hv_winvm_flush_disks();
        }
        NSProcessInfo *process = [NSProcessInfo processInfo];
        double uptime = CFAbsoluteTimeGetCurrent() - _bootStartTime;
        BOOL captureBootScreen = !_displaySuspended && uptime <= 240.0 && (diagTick % 4u) == 1u &&
            process.thermalState < NSProcessInfoThermalStateSerious && !process.lowPowerModeEnabled;
        if (captureBootScreen || getenv("WINIOS_ALWAYS_SCREENSHOT") != NULL) {
            NSString *docs = [self documentsPath];
            NSString *tmpPng = [docs stringByAppendingPathComponent:@"latest_screen.png.tmp"];
            NSString *dstPng = [docs stringByAppendingPathComponent:@"latest_screen.png"];
            if (hv_winvm_save_png(tmpPng.fileSystemRepresentation) == 0) {
                rename(tmpPng.fileSystemRepresentation, dstPng.fileSystemRepresentation);
            }
        }
    }
    [self notifyChanged];
}

/* The renderer explains its failures on stderr, which nothing on an iPhone
   keeps. Save this session's messages next to the status file, and the last
   session's in case it ended in a crash. */
- (void)openRendererLog {
    NSString *path = [[self documentsPath] stringByAppendingPathComponent:@"renderer_log.txt"];
    NSString *last = [[self documentsPath] stringByAppendingPathComponent:@"renderer_log_last.txt"];
    rename(path.fileSystemRepresentation, last.fileSystemRepresentation);
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (dup2(fd, STDERR_FILENO) == STDERR_FILENO) _rendererLog = YES;
    close(fd);
}

- (void)trimRendererLog {
    struct stat st;
    if (_rendererLog && !fstat(STDERR_FILENO, &st) && S_ISREG(st.st_mode) && st.st_size > 2 << 20)
        (void)ftruncate(STDERR_FILENO, 0); /* appending continues at the new end */
}

- (NSString *)wddmErrorKinds {
    uint32_t kind[H3_ERROR_KINDS], count[H3_ERROR_KINDS];
    hv3_error_kinds(kind, count);
    NSMutableArray<NSString *> *list = [NSMutableArray array];
    for (int i = 0; i < H3_ERROR_KINDS && kind[i]; i++)
        [list addObject:[NSString stringWithFormat:@"%04x/%04x*%u", kind[i] >> 16, kind[i] & 0xffffu, count[i]]];
    return [list componentsJoinedByString:@" "];
}

- (void)writeDiagnosticsSnapshot {
    [self trimRendererLog];
    NSString *docs = [self documentsPath];
    NSString *statusFile = [docs stringByAppendingPathComponent:@"boot_status.txt"];
    BOOL running = _vmRunning;
    double uptime = running ? (CFAbsoluteTimeGetCurrent() - _bootStartTime) : 0.0;
    uint32_t w = 0, h = 0;
    if (running && hv_winvm_display_size(&w, &h) != 0) w = h = 0;
    uint64_t frames = [self presentedFrames];
    GLDisplayStats displayStats = glink_stats_snapshot();
    uint64_t wddmCommands = 0, wddmSubmits = 0, wddmErrors = 0;
    int wddmStatus = 0;
    if (running && _wddmRequested) {
        wddmStatus = hv_winvm_wddm_stats(&wddmCommands, &wddmSubmits, &wddmErrors);
        if (!wddmStatus) wddmStatus = -1;
    }

    int kbdReady = 0, tabReady = 0;
    uint64_t usbDelivered = 0;
    uint64_t inputTimes[4]={0};
    if (running) hv_winvm_input_times(inputTimes);
    uint64_t jitUsedBytes = 0, jitCapBytes = 0, jitFullFlushes = 0, wfiTicks = 0;
    uint64_t bankRotations = 0, bankRetained = 0;
    uint64_t profile[HV_PROF_COUNT] = {0};
    uint64_t perf[HV_PERF_COUNT] = {0};
    uint32_t path[HV_PATH_STATS];
    hv_fb_metal_path_stats(path);
    double wfiIdlePct = _lastWfiIdlePct;
    if (running) {
        hv_winvm_usb_stats(&kbdReady, &tabReady, &usbDelivered);
        hv_winvm_engine_stats(&jitUsedBytes, &jitCapBytes, &jitFullFlushes, &wfiTicks,
                              &bankRotations, &bankRetained);
        hv_winvm_profile(profile);
        hv_winvm_memory_io_profile(perf);
        uint64_t nowMach = mach_absolute_time();
        if (_lastMachTicks > 0 && nowMach > _lastMachTicks && wfiTicks >= _lastWfiTicks && _configuredCPUs > 0) {
            double pct = 100.0 * (double)(wfiTicks - _lastWfiTicks) /
                         ((double)(nowMach - _lastMachTicks) * (double)_configuredCPUs);
            if (pct < 0.0) pct = 0.0;
            if (pct > 100.0) pct = 100.0;
            wfiIdlePct = pct;
            _lastWfiIdlePct = pct;
        }
        _lastMachTicks = nowMach;
        _lastWfiTicks = wfiTicks;
    }

    os_unfair_lock_lock(&_metricsLock);
    CGSize pt = _screenSizePts;
    CGFloat scale = _screenScale;
    NSInteger hingeStatus = _hingeStatus;
    double hingeDeg = _hingeAngleDegrees;
    os_unfair_lock_unlock(&_metricsLock);

    NSProcessInfo *process = [NSProcessInfo processInfo];
    NSProcessInfoThermalState thermalState = process.thermalState;
    BOOL lowPowerMode = process.lowPowerModeEnabled;
    uint32_t screenMode = atomic_load(&active_output_size);
    // The Windows resolution service listens only after interactive logon.
    // A monitor connected before that point can miss the original event.
    // Repeat a bounded number of times, only while the two sizes differ.
    if (!running || !screenMode || screenMode!=_lastRequestedMode) {
        _lastRequestedMode = running ? screenMode : 0;
        _resolutionAttempts = 0;
        _nextModeNotify = uptime + 4;
        _dockBase = _dockPrev = displayStats;
        _dockTime=uptime;
        _dockPeakTenths=0;
    }
    if (screenMode && running && wddmStatus>0 && wddmSubmits && hv3_has_frame() &&
        !hv3_firmware_forced() && w && h) {
        if (w==(screenMode>>16) && h==(screenMode&65535u)) {
            _resolutionAttempts=6;
        } else if (_resolutionAttempts<6 && uptime>=_nextModeNotify) {
            hv_virtio_gpu_retry_output();
            static const int backoff[]={6,10,15,20,30,60};
            _nextModeNotify=uptime+backoff[_resolutionAttempts++];
        }
    }
    task_vm_info_data_t memory = {0};
    mach_msg_type_number_t memoryCount = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &memoryCount) != KERN_SUCCESS)
        memory = (task_vm_info_data_t){0};
    /* Reserved holes count as used, so this is what the kernel can still hand
       out. Surfaces and heaps start to fail as it nears zero. */
    uint64_t addressSpan = memory.max_address > memory.min_address ? memory.max_address - memory.min_address : 0;
    uint64_t addressFree = addressSpan > memory.virtual_size ? addressSpan - memory.virtual_size : 0;
    uint64_t shared[4];
    hv3_shared_stats(shared);
    uint64_t order[H3_ORDER_COUNTS];
    hv3_order_stats(order);
    int threadCount = 0;
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t nthreads = 0;
    if (running && _wddmRequested && task_threads(mach_task_self(), &threads, &nthreads) == KERN_SUCCESS) {
        threadCount = (int)nthreads;
        for (mach_msg_type_number_t i=0; i<nthreads; ++i)
            mach_port_deallocate(mach_task_self(), threads[i]);
        vm_deallocate(mach_task_self(), (vm_address_t)threads, nthreads * sizeof(*threads));
    }
    uint64_t metalBytes = running && _wddmRequested ? [MTLCreateSystemDefaultDevice() currentAllocatedSize] : 0;
    NSString *txt = [NSString stringWithFormat:
        @"vm_running: %@\n"
        @"app_build: %@\n"
        @"vm_status: %@\n"
        @"jit_live: %@\n"
        @"jit_status: %@\n"
        @"uptime_sec: %.1f\n"
        @"cpus: %d\n"
        @"ram_mb: %llu\n"
        @"avail_mem_mb: %llu\n"
        @"app_virtual_mb: %llu\n"
        @"app_address_free_mb: %llu\n"
        @"shared_ranges: %llu\n"
        @"shared_mapped_mb: %llu\n"
        @"shared_saved_mb: %llu\n"
        @"renderer_alloc_waits: %llu\n"
        @"app_footprint_mb: %llu\n"
        @"app_regions: %d\n"
        @"app_threads: %d\n"
        @"metal_alloc_mb: %llu\n"
        @"display_trial: %d\n"
        @"display_check: %u\n"
        @"jit_used_mb: %.1f\n"
        @"jit_cap_mb: %.0f\n"
        @"jit_full_flushes: %llu\n"
        @"jit_bank_rotations: %llu\n"
        @"jit_bank_retained: %llu\n"
        @"affine_fast: %llu\n"
        @"affine_split: %llu\n"
        @"affine_miss: %llu\n"
        @"counted_fast: %llu\n"
        @"counted_miss: %llu\n"
        @"translate_ticks: %llu\n"
        @"dispatch_entries: %llu\n"
        @"placed_bytes: %llu\n"
        @"perf_walks: %llu\n"
        @"perf_refills: %llu\n"
        @"perf_switches: %llu\n"
        @"perf_restored: %llu\n"
        @"perf_compact: %llu\n"
        @"perf_io_read_bytes: %llu\n"
        @"perf_io_write_bytes: %llu\n"
        @"perf_io_direct_bytes: %llu\n"
        @"perf_io_host_ticks: %llu\n"
        @"perf_io_dma_ticks: %llu\n"
        @"perf_io_errors: %llu\n"
        @"perf_io_commands: %llu\n"
        @"perf_kernel_local: %llu\n"
        @"device_waits: %llu\n"
        @"device_wait_ms: %.1f\n"
        @"device_wait_longest_ms: %.2f\n"
        @"gpu_thread_turns: %llu\n"
        @"gpu_thread_ms: %.1f\n"
        @"gpu_thread_longest_ms: %.2f\n"
        @"code_made: %llu\n"
        @"code_kept: %llu\n"
        @"code_drops: %llu\n"
        @"code_writes_spared: %llu\n"
        @"monitor_path: %s %s\n"
        @"monitor_push: %u frames, %u late, %u us\n"
        @"monitor_link: %u frames, %u late, %u us, margin %u us\n"
        @"cpu_sleeps: %llu\n"
        @"cpu_wake_ms: %.1f\n"
        @"cpu_spin_hits: %llu\n"
        @"cpu_spin_ms: %.1f\n"
        @"order_ring_waits: %llu\n"
        @"order_encoder_waits: %llu\n"
        @"order_wait_ms: %.1f\n"
        @"order_timeouts: %llu\n"
        @"order_circles: %llu\n"
        @"order_gpu_waits: %llu\n"
        @"order_useful: %llu\n"
        @"order_late: %llu\n"
        @"order_longest_ms: %.2f\n"
        @"wfi_idle_pct: %.1f\n"
        @"thermal_state: %ld\n"
        @"low_power_mode: %d\n"
        @"display_limit_hz: %u\n"
        @"fixed_60: %d\n"
        @"external_width: %u\n"
        @"external_height: %u\n"
        @"fb_size: %ux%u\n"
        @"frames_presented: %llu\n"
        @"gpu_upload_bytes: %llu\n"
        @"gpu_upload_frames: %llu\n"
        @"gpu_submitted: %llu\n"
        @"gpu_presented: %llu\n"
        @"gpu_preview_submitted: %llu\n"
        @"gpu_preview_presented: %llu\n"
        @"gpu_late_intervals: %llu\n"
        @"gpu_present_intervals: %llu\n"
        @"gpu_interval_us: %llu\n"
        @"gpu_missing_present_time: %llu\n"
        @"gpu_direct_presented: %llu\n"
        @"gpu_direct_dropped: %llu\n"
        @"gpu_direct_coalesced: %llu\n"
        @"gpu_direct_late_8: %llu\n"
        @"gpu_direct_late_16: %llu\n"
        @"gpu_direct_late_33: %llu\n"
        @"gpu_direct_latency_us: %llu\n"
        @"gpu_direct_samples: %llu\n"
        @"wddm_status: %d\n"
        @"wddm_phase: %d\n"
        @"wddm_commands: %llu\n"
        @"wddm_submits: %llu\n"
        @"wddm_errors: %llu\n"
        @"wddm_last_error: %u\n"
        @"wddm_error_kinds: %@\n"
        @"usb_touch_reports: %llu\n"
        @"usb_mouse_reports: %llu\n"
        @"usb_timed_reports: %llu\n"
        @"usb_delay_us: %llu\n"
        @"usb_late_reports: %llu\n"
        @"usb_kbd_ready: %d\n"
        @"usb_tab_ready: %d\n"
        @"usb_delivered: %llu\n"
        @"share_up: %d\n"
        @"oauth_safari: %d\n"
        @"hinge_status: %ld\n"
        @"hinge_angle_deg: %.1f\n"
        @"screen_pts: %.0fx%.0f @%.0fx\n",
        running ? @"true" : @"false",
        [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"] ?: @"",
        _vmStatus ?: @"",
        self.isJITLive ? @"true" : @"false",
        self.jitStatusText ?: @"",
        uptime,
        _configuredCPUs,
        _configuredRamMB,
        [self availableMemoryMB],
        (uint64_t)(memory.virtual_size >> 20),
        addressFree >> 20,
        shared[0], shared[1] >> 20, shared[2] >> 20, shared[3],
        (uint64_t)(memory.phys_footprint >> 20),
        (int)memory.region_count,
        threadCount,
        metalBytes >> 20,
        [[NSUserDefaults.standardUserDefaults stringForKey:@"windows.displayTrial"] isEqualToString:
          [NSUserDefaults.standardUserDefaults stringForKey:@"windows.vm.machineID"]],
        hv3_color_test_state(),
        (double)jitUsedBytes / (1024.0 * 1024.0),
        (double)jitCapBytes / (1024.0 * 1024.0),
        jitFullFlushes,
        bankRotations,
        bankRetained,
        profile[HV_PROF_AFFINE_FAST],
        profile[HV_PROF_AFFINE_SPLIT],
        profile[HV_PROF_AFFINE_MISS],
        profile[HV_PROF_COUNTED_FAST],
        profile[HV_PROF_COUNTED_MISS],
        profile[HV_PROF_TRANSLATE_TICKS],
        profile[HV_PROF_DISPATCH_ENTRIES],
        profile[HV_PROF_PLACED_BYTES],
        perf[HV_PERF_WALKS],
        perf[HV_PERF_REFILLS],
        perf[HV_PERF_SWITCHES],
        perf[HV_PERF_RESTORED],
        perf[HV_PERF_COMPACT],
        perf[HV_PERF_IO_READ_BYTES],
        perf[HV_PERF_IO_WRITE_BYTES],
        perf[HV_PERF_IO_DIRECT_BYTES],
        perf[HV_PERF_IO_HOST_TICKS],
        perf[HV_PERF_IO_DMA_TICKS],
        perf[HV_PERF_IO_ERRORS],
        perf[HV_PERF_IO_COMMANDS],
        perf[HV_PERF_KERNEL_LOCAL],
        perf[HV_PERF_DEV_WAITS],
        perf[HV_PERF_DEV_WAIT_TICKS] / 24000.0, /* the counter runs at 24 MHz */
        perf[HV_PERF_DEV_WAIT_LONGEST] / 24000.0,
        perf[HV_PERF_GPU_BATCHES],
        perf[HV_PERF_GPU_TICKS] / 24000.0,
        perf[HV_PERF_GPU_LONGEST] / 24000.0,
        perf[HV_PERF_CODE_MADE], perf[HV_PERF_CODE_REVIVED], perf[HV_PERF_CODE_DROPS], perf[HV_PERF_CODE_SPARED],
        path[0] ? "chosen" : "trying", path[1] == HV_PATH_LINK ? "link" : "push",
        path[2], path[3], path[4], path[5], path[6], path[7], path[8],
        perf[HV_PERF_SLEEPS],
        perf[HV_PERF_WAKE_TICKS] / 24000.0,
        perf[HV_PERF_SPIN_HITS],
        perf[HV_PERF_SPIN_TICKS] / 24000.0,
        order[0], order[1], order[2] / 1000.0, order[3], order[4], order[5], order[6], order[7],
        order[8] / 1000.0,
        wfiIdlePct,
        (long)thermalState,
        lowPowerMode,
        display_frame_limit(thermalState, lowPowerMode),
        [NSUserDefaults.standardUserDefaults boolForKey:@"windows.fixed60"],
        screenMode >> 16, screenMode & 0xffffu,
        w, h,
        frames,
        displayStats.upload_bytes,
        displayStats.upload_frames,
        displayStats.submitted,
        displayStats.presented,
        displayStats.preview_submitted,
        displayStats.preview_presented,
        displayStats.late_intervals,
        displayStats.present_intervals,
        displayStats.interval_us,
        displayStats.missing_present_time,
        displayStats.direct_presented,
        displayStats.direct_dropped,
        displayStats.direct_coalesced,
        displayStats.direct_late_8,
        displayStats.direct_late_16,
        displayStats.direct_late_33,
        displayStats.direct_latency_us,
        displayStats.direct_samples,
        wddmStatus,
        _wddmRequested ? hv3_runtime_status() : 0,
        wddmCommands,
        wddmSubmits,
        wddmErrors,
        running ? hv_winvm_wddm_error() : 0,
        [self wddmErrorKinds],
        running ? hv_winvm_touch_reports() : 0,
        inputTimes[0],inputTimes[1],inputTimes[2],inputTimes[3],
        kbdReady,
        tabReady,
        usbDelivered,
        running ? hv_winvm_share_up() : 0,
        hv_share_url_handler_enabled(),
        (long)hingeStatus,
        hingeDeg,
        pt.width, pt.height, scale];
    [txt writeToFile:statusFile atomically:YES encoding:NSUTF8StringEncoding error:nil];
    if (_rendererLog && running && (uptime < _rendererLogTime || uptime - _rendererLogTime >= 5)) {
        _rendererLogTime = uptime;
        fprintf(stderr, "winvm: %.0fs free address %llu MB, footprint %llu MB, available %llu MB, metal %llu MB, "
                "threads %d, shared %llu/%llu MB saved %llu MB, waits %llu, frames %llu, thermal %ld, errors %s\n",
                uptime, addressFree >> 20, (uint64_t)memory.phys_footprint >> 20, [self availableMemoryMB],
                metalBytes >> 20, threadCount, shared[0], shared[1] >> 20, shared[2] >> 20, shared[3],
                displayStats.direct_presented, (long)thermalState, [self wddmErrorKinds].UTF8String);
    }
    // The dock occupies the USB port, so a PC cannot monitor the session
    // live. Retain the last connected display sample, only aggregate data.
    if (running && screenMode) {
        if (uptime - _dockTime >= 1.5) {
            double span=uptime-_dockTime;
            uint64_t rate=(uint64_t)(10.0*(displayStats.direct_presented-_dockPrev.direct_presented)/span+0.5);
            if (span<=4.5 && rate>_dockPeakTenths) _dockPeakTenths=rate;
            _dockPrev=displayStats;
            _dockTime=uptime;
        }
        NSString *record=[NSString stringWithFormat:
            @"build=%@\noutput=%ux%u\nguest=%ux%u\nlimit=%u\nmouse=%llu\nreports=%llu\ndelay_us=%llu\nlate=%llu\nshown=%llu\nnotices=%u\nacks=%u\n"
            @"peak_tenths=%llu\nframes=%llu\nsamples=%llu\nlatency_us=%llu\nlate_display=%llu\ndropped=%llu\ncoalesced=%llu\nwaiting=%u\n",
            [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleVersion"],
            screenMode>>16, screenMode&65535u,w,h,display_frame_limit(thermalState,lowPowerMode),
            inputTimes[0],inputTimes[1],inputTimes[2],inputTimes[3],displayStats.direct_presented,
            hv_virtio_gpu_mode_events(),hv_virtio_gpu_mode_acks(),
            _dockPeakTenths,displayStats.direct_presented-_dockBase.direct_presented,
            displayStats.direct_samples-_dockBase.direct_samples,
            displayStats.direct_latency_us-_dockBase.direct_latency_us,
            displayStats.direct_late_33-_dockBase.direct_late_33,
            displayStats.direct_dropped-_dockBase.direct_dropped,
            displayStats.direct_coalesced-_dockBase.direct_coalesced,
            atomic_load(&hv_monitor_depth)];
        [record writeToFile:[[self documentsPath] stringByAppendingPathComponent:@"dock_status.txt"]
                 atomically:YES encoding:NSUTF8StringEncoding error:nil];
        [WinDockInput.shared.record writeToFile:[[self documentsPath] stringByAppendingPathComponent:@"dock_input.txt"]
                                     atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
}

- (void)handleVMExitWithReason:(NSString *)reason {
    atomic_store(&high_refresh_3d, 0);
    if (_wddmRequested) [NSUserDefaults.standardUserDefaults removeObjectForKey:@"windows.interrupted3D"];
    _vmRunning = NO;
    hv_winvm_set_display_layer(NULL);
    [self stopDiagTimer];
    [[UIApplication sharedApplication] setIdleTimerDisabled:NO];
    _vmStatus = [NSString stringWithFormat:@"Stopped (%@)", reason];
    dispatch_async(_diagQueue, ^{ [self writeDiagnosticsSnapshot]; });
    [self notifyChanged];
}

- (NSString *)gameControllerName {
    return _gameController ? (_gameController.vendorName ?: @"Game Controller") : nil;
}

- (void)onGameControllersChanged:(NSNotification *)note {
    (void)note;
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ [self onGameControllersChanged:nil]; });
        return;
    }
    NSArray<GCController *> *controllers = GCController.controllers;
    if (!_gameController || ![controllers containsObject:_gameController]) {
        _gameController.extendedGamepad.valueChangedHandler = nil;
        _gameController = nil;
        for (GCController *candidate in controllers) {
            if (candidate.extendedGamepad) {
                _gameController = candidate;
                break;
            }
        }
        _gameController.handlerQueue = dispatch_get_main_queue();
        __weak typeof(self) weakSelf = self;
        _gameController.extendedGamepad.valueChangedHandler = ^(GCExtendedGamepad *gamepad, GCControllerElement *element) {
            (void)element;
            typeof(self) strongSelf = weakSelf;
            if (strongSelf && strongSelf->_gameController.extendedGamepad == gamepad) {
                [strongSelf sendGamepadState:gamepad];
            }
        };
        [self notifyChanged];
    }
    [self sendGamepadState:_gameController.extendedGamepad];
}

static int16_t stick_axis(float value) {
    return (int16_t)lroundf(fmaxf(-1.0f, fminf(1.0f, value)) * 32767.0f);
}

static uint8_t trigger_axis(float value) {
    return (uint8_t)lroundf(fmaxf(0.0f, fminf(1.0f, value)) * 255.0f);
}

static uint8_t dpad_hat(GCControllerDirectionPad *dpad) {
    if (dpad.up.isPressed) return dpad.right.isPressed ? 1 : dpad.left.isPressed ? 7 : 0;
    if (dpad.down.isPressed) return dpad.right.isPressed ? 3 : dpad.left.isPressed ? 5 : 4;
    if (dpad.right.isPressed) return 2;
    if (dpad.left.isPressed) return 6;
    return HV_GAMEPAD_CENTERED_HAT;
}

- (void)configureControllerButtons:(NSArray<NSNumber *> *)buttons deadZone:(double)deadZone {
    _controllerButtons = [buttons copy];
    _controllerDeadZone = (float)fmax(0.0, fmin(0.4, deadZone));
    [self sendGamepadState:_gameController.extendedGamepad];
}

static float stick_scale(float x, float y, float deadZone) {
    if (deadZone <= 0) return 1;
    float magnitude = hypotf(x, y);
    if (magnitude <= deadZone) return 0;
    return fminf(1.0f, (magnitude - deadZone) / (1.0f - deadZone)) / magnitude;
}

- (void)sendGamepadState:(GCExtendedGamepad *)gamepad {
    if (!_vmRunning) return;
    if (!gamepad) {
        hv_winvm_gamepad(NULL);
        return;
    }
    if (_displaySuspended) return;

    float lx = gamepad.leftThumbstick.xAxis.value, ly = -gamepad.leftThumbstick.yAxis.value;
    float rx = gamepad.rightThumbstick.xAxis.value, ry = -gamepad.rightThumbstick.yAxis.value;
    float leftScale = stick_scale(lx, ly, _controllerDeadZone);
    float rightScale = stick_scale(rx, ry, _controllerDeadZone);
    HvGamepadState state = {
        .left_x = stick_axis(lx * leftScale),
        .left_y = stick_axis(ly * leftScale),
        .right_x = stick_axis(rx * rightScale),
        .right_y = stick_axis(ry * rightScale),
        .left_trigger = trigger_axis(gamepad.leftTrigger.value),
        .right_trigger = trigger_axis(gamepad.rightTrigger.value),
        .hat = dpad_hat(gamepad.dpad),
    };
    GCControllerButtonInput * __unsafe_unretained buttons[] = {
        gamepad.buttonA, gamepad.buttonB, gamepad.buttonX, gamepad.buttonY,
        gamepad.leftShoulder, gamepad.rightShoulder, gamepad.buttonOptions, gamepad.buttonMenu,
        gamepad.leftThumbstickButton, gamepad.rightThumbstickButton, gamepad.buttonHome,
        gamepad.leftTrigger, gamepad.rightTrigger,
    };
    for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; i++) {
        NSInteger output = i < _controllerButtons.count ? _controllerButtons[i].integerValue : (NSInteger)i;
        if (buttons[i].isPressed && output >= 0 && output < (NSInteger)(sizeof buttons / sizeof buttons[0])) {
            state.buttons |= (uint16_t)(1u << output);
        }
    }
    hv_winvm_gamepad(&state);
}

- (void)sendMouseX:(int32_t)x y:(int32_t)y buttons:(uint8_t)buttons wheel:(int8_t)wheel {
    if (_vmRunning) hv_winvm_mouse(x,y,buttons,wheel);
}

- (void)sendTabletNormalizedX:(double)x y:(double)y buttons:(uint8_t)buttons wheel:(int8_t)wheel {
    if (!_vmRunning) return;
    hv_winvm_tablet(x, y, buttons, wheel);
}

- (void)sendKeyHid:(uint8_t)usage down:(BOOL)down {
    if (!_vmRunning) return;
    hv_winvm_key_hid(usage, down ? 1 : 0);
}

- (void)tapKeyHid:(uint8_t)usage {
    if (!_vmRunning) return;
    hv_winvm_key_hid(usage, 1);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(35 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        hv_winvm_key_hid(usage, 0);
    });
}

- (void)sendKeyComboWithModifiers:(NSArray<NSNumber *> *)modifiers key:(uint8_t)usage {
    if (!_vmRunning) return;
    for (NSNumber *m in modifiers) {
        hv_winvm_key_hid((uint8_t)m.unsignedCharValue, 1);
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(18 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        if (usage != 0) hv_winvm_key_hid(usage, 1);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(38 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (usage != 0) hv_winvm_key_hid(usage, 0);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(15 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                for (NSNumber *m in [modifiers reverseObjectEnumerator]) {
                    hv_winvm_key_hid((uint8_t)m.unsignedCharValue, 0);
                }
            });
        });
    });
}

- (void)sendWindowsKey {
    [self tapKeyHid:0xe3]; /* Left GUI / Windows key */
}

- (void)sendEscape {
    [self tapKeyHid:0x29]; /* Escape */
}

- (void)sendAltTab {
    [self sendKeyComboWithModifiers:@[@(0xe2)] key:0x2b];
}

- (void)sendCtrlAltDel {
    if (!_vmRunning) return;
    hv_winvm_send_ctrl_alt_del();
}

- (void)pressPowerButton {
    if (!_vmRunning) return;
    hv_winvm_power_button();
}

- (void)flushDisks {
    if (!_vmRunning) return;
    hv_winvm_flush_disks();
}

- (void)stopVM {
    if (!_vmRunning) return;
    hv_winvm_stop();
}

- (BOOL)useSafariForGuestLinks {
    return hv_share_url_handler_enabled() != 0;
}

- (void)setUseSafariForGuestLinks:(BOOL)useSafariForGuestLinks {
    hv_share_set_url_handler_enabled(useSafariForGuestLinks ? 1 : 0);
    [[NSUserDefaults standardUserDefaults] setBool:useSafariForGuestLinks forKey:@"winios.safariOAuthV2"];
}

- (nullable NSString *)takeGuestOpenURL {
    char *raw = hv_share_take_open_url();
    if (!raw) return nil;
    NSString *s = [NSString stringWithUTF8String:raw];
    free(raw);
    return s;
}

- (BOOL)takeGuestOAuthDone {
    return hv_share_take_oauth_done() != 0;
}

@end
