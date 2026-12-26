/* SPDX-License-Identifier: GPL-2.0-or-later */
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/* A wired mouse and keyboard, passed to the guest's USB devices as they are:
   relative motion, buttons and wheel clicks, and HID key codes. Everything
   runs on one high-priority queue. Neither UIKit, the main thread nor the
   system pointer's position take part. */
@interface WinDockInput : NSObject

@property (class, nonatomic, readonly) WinDockInput *shared;

@property (nonatomic, readonly) NSInteger mouseCount;
@property (nonatomic, readonly) BOOL hasKeyboard;
/* Counts of events only. Keys and positions are never recorded. */
@property (nonatomic, readonly) NSString *report;
@property (nonatomic, readonly) NSString *record;

/* Main thread. Looks for newly attached devices each time it is called.
   Turning a device off releases whatever it was holding down. */
- (void)useMouse:(BOOL)mouse keyboard:(BOOL)keyboard NS_SWIFT_NAME(use(mouse:keyboard:));

/* On iPhone the mouse needs AssistiveTouch, and iOS doesn't always report its
   buttons or wheel as raw events. These carry the click or wheel UIKit saw.
   They are ignored for good once the same control arrives raw. */
- (void)touchButton:(uint8_t)bit down:(BOOL)down NS_SWIFT_NAME(touch(button:down:));
- (void)touchWheel:(NSInteger)steps NS_SWIFT_NAME(touch(wheel:));

@end

NS_ASSUME_NONNULL_END
