// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef WINVM_FB_DAMAGE_H
#define WINVM_FB_DAMAGE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* One tracker per destination texture, serialized by the presenter. Start
   with a zero-initialized tracker. The tracked snapshot owns its pixels and
   never refers back to guest RAM after scan returns. */
enum {
    HV_FB_DAMAGE_ROWS = 16,
    HV_FB_DAMAGE_MAX_DIM = 8192,
    HV_FB_DAMAGE_MAX_BANDS = HV_FB_DAMAGE_MAX_DIM / HV_FB_DAMAGE_ROWS
};

typedef struct HvFbBand {
    uint32_t y, height;
} HvFbBand;

typedef struct HvFbDamage {
    uint8_t *pixels;
    uint32_t width, height, stride, count;
    HvFbBand bands[HV_FB_DAMAGE_MAX_BANDS];
    uint8_t pending[HV_FB_DAMAGE_MAX_BANDS];
    int invalid;
} HvFbDamage;

static inline void hv_fb_damage_destroy(HvFbDamage *d) {
    if (!d) return;
    free(d->pixels);
    memset(d, 0, sizeof *d);
}

/* Call only after enqueueing all of the pending regions, in order.
   A skipped drawable or a busy staging slot must leave them pending. */
static inline void hv_fb_damage_commit(HvFbDamage *d) {
    if (!d) return;
    d->count = 0;
    memset(d->pending, 0, sizeof d->pending);
}

static inline void hv_fb_damage_invalidate(HvFbDamage *d) {
    if (d) d->invalid = 1;
}

static inline int hv_fb_damage_pitch(uint32_t bytes, uint32_t rows, uint32_t pitch) {
    return rows && pitch >= bytes &&
           (uint64_t)(rows - 1) * pitch + bytes <= (uint64_t)PTRDIFF_MAX;
}

/* Pixels are four bytes wide. Ignore row padding even when it changes.
   The caller provides non-overlapping storage for the indicated extents. */
static inline void hv_fb_damage_rows(uint8_t *dst, uint32_t dp, const uint8_t *src,
                                     uint32_t sp, uint32_t bytes, uint32_t rows) {
    if (dp == bytes && sp == bytes) {
        memcpy(dst, src, (size_t)rows * bytes);
    } else {
        for (uint32_t y = 0; y < rows; ++y)
            memcpy(dst + (size_t)y * dp, src + (size_t)y * sp, bytes);
    }
}

/* Returns 1 if there is work to submit, 0 if unchanged, -1 on failure.
   A rejected frame leaves the prior snapshot and its pending ranges intact.
   When a scanout generation is available, the presenter can skip the scan
   entirely on an unchanged generation. For guest-owned RAMFB a sampled
   hash could miss a cursor or single-pixel change, so compare every band. */
static inline int hv_fb_damage_scan(HvFbDamage *d, const uint8_t *pixels,
                                   uint32_t width, uint32_t height, uint32_t stride, int force) {
    if (!d || !pixels || !width || width > HV_FB_DAMAGE_MAX_DIM ||
        !height || height > HV_FB_DAMAGE_MAX_DIM ||
        !hv_fb_damage_pitch(width * 4, height, stride)) return -1;
    const uint32_t bytes = width * 4;
    if (!d->pixels || width != d->width || height != d->height) {
        uint8_t *p = (uint8_t *)realloc(d->pixels, (size_t)bytes * height);
        if (!p) return -1;
        d->pixels = p;
        d->width = width;
        d->height = height;
        d->stride = bytes;
        force = 1;
    }
    if (force || d->invalid) {
        hv_fb_damage_rows(d->pixels, bytes, pixels, stride, bytes, height);
        d->invalid = 0;
        d->count = 1;
        d->bands[0].y = 0;
        d->bands[0].height = height;
        memset(d->pending, 1, sizeof d->pending);
        return 1;
    }

    d->count = 0;
    for (uint32_t y = 0, index = 0; y < height; y += HV_FB_DAMAGE_ROWS, ++index) {
        const uint32_t rows = height-y < HV_FB_DAMAGE_ROWS ? height-y : HV_FB_DAMAGE_ROWS;
        const uint8_t *src = pixels + (size_t)y * stride;
        uint8_t *snapshot = d->pixels + (size_t)y * bytes;
        int changed = 0;
        if (bytes == stride) {
            changed = memcmp(src, snapshot, (size_t)rows * bytes);
        } else {
            for (uint32_t i = 0; i < rows && !changed; ++i)
                changed = memcmp(src + (size_t)i * stride, snapshot + (size_t)i * bytes, bytes);
        }
        if (changed) {
            hv_fb_damage_rows(snapshot, bytes, src, stride, bytes, rows);
            d->pending[index] = 1;
        }
        if (!d->pending[index]) continue;
        if (index && d->pending[index-1]) {
            d->bands[d->count-1].height += rows;
        } else {
            d->bands[d->count].y = y;
            d->bands[d->count++].height = rows;
        }
    }
    return d->count != 0;
}

/* Copy the dirty regions into a free staging slot. Pixels elsewhere in this
   slot can be stale. Only blit the reported bands into the destination. */
static inline int hv_fb_damage_copy(const HvFbDamage *d, uint8_t *dst, uint32_t dst_stride) {
    if (!d || !d->pixels || !dst || !hv_fb_damage_pitch(d->stride, d->height, dst_stride)) return -1;
    for (uint32_t i = 0; i < d->count; ++i) {
        const HvFbBand *b = &d->bands[i];
        hv_fb_damage_rows(dst + (size_t)b->y * dst_stride, dst_stride,
                          d->pixels + (size_t)b->y * d->stride, d->stride, d->stride, b->height);
    }
    return 0;
}

#endif
