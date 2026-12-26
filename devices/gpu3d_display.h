// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif
void hv3_force_firmware(int enabled);
int hv3_firmware_forced(void);
int hv3_has_frame(void);
void hv3_start_color_test(void);
uint32_t hv3_color_test_state(void);
int hv3_display_size(uint32_t *w, uint32_t *h);

#ifdef __OBJC__
/* Host coordinates of a crop and cursor, in source pixels. The presenter's
   completion block retains owner until all GPU reads of the texture finish. */
typedef struct Hv3Frame {
    uint64_t generation;
    uint32_t x, y, width, height;
    int64_t cursor_x, cursor_y;
    uint64_t flip;
    double published;
} Hv3Frame;
id<MTLTexture> hv3_frame(Hv3Frame *frame, id<MTLTexture> __autoreleasing *cursor,
                         id __autoreleasing *owner);
#endif
#ifdef __cplusplus
}
#endif
