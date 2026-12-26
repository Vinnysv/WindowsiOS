// SPDX-License-Identifier: GPL-2.0-or-later
#import "WinDockInput.h"
#import "winios_bridge.h"
#import <GameController/GameController.h>

#include <math.h>
#include <stdatomic.h>

#include "winvm.h"

enum { LEFT = 1, RIGHT = 2, MIDDLE = 4, BACK = 8, FORWARD = 16 };

@implementation WinDockInput {
    dispatch_queue_t _queue;

    /* Main thread */
    NSArray<GCMouse *> *_mice;
    GCKeyboard *_keyboard;

    /* _queue */
    NSUInteger _mouseToken, _keyToken;
    BOOL _mouseOn;
    float _x, _y, _wheel;
    CFTimeInterval _wheelTime;
    uint8_t _buttons, _touchButtons, _rawSeen;
    BOOL _wheelSeen;
    uint8_t _keys[32];

    _Atomic uint64_t _moves, _clicks, _wheels, _touchClicks, _touchWheels, _keyEvents, _early;
}

+ (WinDockInput *)shared {
    static WinDockInput *input;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ input = [[self alloc] init]; });
    return input;
}

- (instancetype)init {
    if ((self = [super init])) {
        _queue = dispatch_queue_create("WindowsiOS.Desk.Input",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        _mice = @[];
    }
    return self;
}

- (NSInteger)mouseCount { return (NSInteger)_mice.count; }
- (BOOL)hasKeyboard { return _keyboard != nil; }

- (NSString *)report {
    return [NSString stringWithFormat:
        @"Mouse interfaces  %lu\nKeyboard  %@\nRaw moves  %llu\nRaw clicks / wheel  %llu / %llu\nTouch clicks / wheel  %llu / %llu\nKeys  %llu",
        (unsigned long)_mice.count, _keyboard ? @"Connected" : @"Not connected",
        atomic_load(&_moves), atomic_load(&_clicks), atomic_load(&_wheels),
        atomic_load(&_touchClicks), atomic_load(&_touchWheels), atomic_load(&_keyEvents)];
}

- (NSString *)record {
    return [NSString stringWithFormat:
        @"raw_moves=%llu\nraw_clicks=%llu\nraw_wheel=%llu\ntouch_clicks=%llu\ntouch_wheel=%llu\nkeys=%llu\nearly=%llu\n",
        atomic_load(&_moves), atomic_load(&_clicks), atomic_load(&_wheels),
        atomic_load(&_touchClicks), atomic_load(&_touchWheels), atomic_load(&_keyEvents), atomic_load(&_early)];
}

#pragma mark - To the guest, on _queue

- (void)sendX:(int)x y:(int)y wheel:(int)wheel {
    if (!WinIOSBridge.shared.isVMRunning) return;
    hv_winvm_mouse(x, y, _buttons | _touchButtons, (int8_t)wheel);
}

- (void)moveX:(float)dx y:(float)dy {
    if (!isfinite(dx) || !isfinite(dy)) return;
    atomic_fetch_add_explicit(&_moves, 1, memory_order_relaxed);
    /* Motion from before Windows has started the mouse would arrive as one jump. */
    if (!WinIOSBridge.shared.isVMRunning || !hv_winvm_mouse_ready()) {
        atomic_fetch_add_explicit(&_early, 1, memory_order_relaxed);
        _x = _y = 0;
        return;
    }
    _x += fmaxf(-32000, fminf(32000, dx));
    _y -= fmaxf(-32000, fminf(32000, dy)); /* GameController's Y points up */
    int x = (int)_x, y = (int)_y;
    _x -= x;
    _y -= y;
    if (x || y) [self sendX:x y:y wheel:0];
}

- (void)button:(uint8_t)bit down:(BOOL)down {
    atomic_fetch_add_explicit(&_clicks, down, memory_order_relaxed);
    uint8_t before = _buttons | _touchButtons;
    _rawSeen |= bit;
    _touchButtons &= ~bit;
    if (down) _buttons |= bit;
    else _buttons &= ~bit;
    if ((_buttons | _touchButtons) != before) [self sendX:0 y:0 wheel:0];
}

/* The raw wheel's vertical axis is x, negative away from the user. HID counts
   that direction as positive. iOS may scale a notch below 1, so the first
   event after a pause always moves by at least one step. */
- (void)wheelX:(float)value {
    if (!isfinite(value) || value == 0) return;
    atomic_fetch_add_explicit(&_wheels, 1, memory_order_relaxed);
    _wheelSeen = YES;
    float amount = fmaxf(-12, fminf(12, -value));
    CFTimeInterval now = CACurrentMediaTime();
    if (now - _wheelTime > 0.15 || amount * _wheel < 0) {
        _wheel = 0;
        if (fabsf(amount) < 1) amount = amount < 0 ? -1 : 1;
    }
    _wheelTime = now;
    _wheel += amount;
    int steps = (int)_wheel;
    _wheel -= steps;
    if (steps) [self sendX:0 y:0 wheel:steps];
}

- (void)key:(NSInteger)code down:(BOOL)down {
    if (code < 4 || code > 0xe7) return;
    uint8_t bit = (uint8_t)(1u << (code & 7));
    if (!!(_keys[code >> 3] & bit) == !!down) return;
    if (down && !WinIOSBridge.shared.isVMRunning) return;
    _keys[code >> 3] ^= bit;
    atomic_fetch_add_explicit(&_keyEvents, down, memory_order_relaxed);
    hv_winvm_key_hid((uint8_t)code, down);
}

- (void)releaseMouse {
    ++_mouseToken;
    BOOL held = _buttons | _touchButtons;
    _buttons = _touchButtons = 0;
    _x = _y = _wheel = 0;
    if (held) [self sendX:0 y:0 wheel:0];
}

- (void)releaseKeys {
    ++_keyToken;
    for (NSInteger code = 4; code <= 0xe7; code++)
        if (_keys[code >> 3] & (1u << (code & 7))) [self key:code down:NO];
}

#pragma mark - What UIKit saw instead

- (void)touchButton:(uint8_t)bit down:(BOOL)down {
    dispatch_async(_queue, ^{
        if (!self->_mouseOn || (self->_rawSeen & bit)) return;
        if (!!(self->_touchButtons & bit) == !!down) return;
        self->_touchButtons ^= bit;
        atomic_fetch_add_explicit(&self->_touchClicks, down, memory_order_relaxed);
        [self sendX:0 y:0 wheel:0];
    });
}

- (void)touchWheel:(NSInteger)steps {
    int amount = (int)MAX(-12, MIN(12, steps));
    if (!amount) return;
    dispatch_async(_queue, ^{
        if (!self->_mouseOn || self->_wheelSeen) return;
        atomic_fetch_add_explicit(&self->_touchWheels, 1, memory_order_relaxed);
        [self sendX:0 y:0 wheel:amount];
    });
}

#pragma mark - Devices, on the main thread

- (void)bindMouse:(GCMouse *)mouse token:(NSUInteger)token {
    GCMouseInput *input = mouse.mouseInput;
    if (!input) return;
    mouse.handlerQueue = _queue;
    __weak WinDockInput *weak = self;
    input.mouseMovedHandler = ^(GCMouseInput *source, float dx, float dy) {
        WinDockInput *me = weak;
        if (me && me->_mouseToken == token) [me moveX:dx y:dy];
    };
    void (^bind)(GCControllerButtonInput *, uint8_t) = ^(GCControllerButtonInput *button, uint8_t bit) {
        button.pressedChangedHandler = ^(GCControllerButtonInput *source, float value, BOOL pressed) {
            WinDockInput *me = weak;
            if (me && me->_mouseToken == token) [me button:bit down:pressed];
        };
    };
    bind(input.leftButton, LEFT);
    bind(input.rightButton, RIGHT);
    bind(input.middleButton, MIDDLE);
    NSArray<GCControllerButtonInput *> *side = input.auxiliaryButtons;
    if (side.count > 0) bind(side[0], BACK);
    if (side.count > 1) bind(side[1], FORWARD);
    input.scroll.valueChangedHandler = ^(GCControllerDirectionPad *source, float x, float y) {
        WinDockInput *me = weak;
        if (me && me->_mouseToken == token) [me wheelX:x];
    };
}

static void unbindMouse(GCMouse *mouse) {
    GCMouseInput *input = mouse.mouseInput;
    input.mouseMovedHandler = nil;
    input.leftButton.pressedChangedHandler = nil;
    input.rightButton.pressedChangedHandler = nil;
    input.middleButton.pressedChangedHandler = nil;
    for (GCControllerButtonInput *button in input.auxiliaryButtons) button.pressedChangedHandler = nil;
    input.scroll.valueChangedHandler = nil;
}

- (void)useMouse:(BOOL)useMouse keyboard:(BOOL)useKeyboard {
    /* Receivers and keyboards often show up as a second, motionless mouse.
       Listen to every one of them. */
    NSMutableArray<GCMouse *> *mice = [NSMutableArray array];
    if (useMouse) {
        [mice addObjectsFromArray:GCMouse.mice];
        GCMouse *current = GCMouse.current;
        if (current && ![mice containsObject:current]) [mice addObject:current];
    }
    if (!useMouse) dispatch_sync(_queue, ^{
        self->_mouseOn = NO;
        if (self->_touchButtons) [self releaseMouse];
    });
    else dispatch_async(_queue, ^{ self->_mouseOn = YES; });
    BOOL lost = NO;
    for (GCMouse *mouse in _mice) lost |= mouse.mouseInput && !mouse.mouseInput.mouseMovedHandler;
    if (lost || ![[NSSet setWithArray:mice] isEqualToSet:[NSSet setWithArray:_mice]]) {
        for (GCMouse *mouse in _mice) unbindMouse(mouse);
        __block NSUInteger token;
        dispatch_sync(_queue, ^{
            [self releaseMouse];
            token = self->_mouseToken;
        });
        for (GCMouse *mouse in mice) [self bindMouse:mouse token:token];
        _mice = [mice copy];
    }

    GCKeyboard *keyboard = useKeyboard ? GCKeyboard.coalescedKeyboard : nil;
    if (keyboard != _keyboard || (keyboard.keyboardInput && !keyboard.keyboardInput.keyChangedHandler)) {
        _keyboard.keyboardInput.keyChangedHandler = nil;
        __block NSUInteger token;
        dispatch_sync(_queue, ^{
            [self releaseKeys];
            token = self->_keyToken;
        });
        _keyboard = keyboard;
        keyboard.handlerQueue = _queue;
        __weak WinDockInput *weak = self;
        keyboard.keyboardInput.keyChangedHandler =
            ^(GCKeyboardInput *source, GCControllerButtonInput *key, GCKeyCode code, BOOL pressed) {
            WinDockInput *me = weak;
            if (me && me->_keyToken == token) [me key:code down:pressed];
        };
    }
}

@end
