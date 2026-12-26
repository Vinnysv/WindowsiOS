// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#ifdef __OBJC__
#import <Metal/Metal.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif
#ifdef __OBJC__
// A published texture is immutable. Acquire returns nil for stale frames.
void glink_publish(id<MTLTexture> texture, uint32_t sequence);
id<MTLTexture> glink_acquire(uint32_t *sequence);
#endif
void glink_clear_preview(void);
void glink_preview_enable(int enabled);
int glink_preview_enabled(void);
int glink_preview_available(void);
#ifdef __cplusplus
}
#endif
