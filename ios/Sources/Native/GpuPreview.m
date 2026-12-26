// SPDX-License-Identifier: GPL-2.0-or-later
#import "gpu_preview.h"
#import <os/lock.h>
#include <stdbool.h>
#include <time.h>

// The transport publishes only completed, immutable Metal textures. A renderer
// that already acquired an image may retain it while the next one replaces it.
static os_unfair_lock previewLock = OS_UNFAIR_LOCK_INIT;
static id<MTLTexture> latest;
static uint32_t frameSequence;
static uint64_t publishedAt;
static bool approved;

static uint64_t monotonicNS(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static bool freshLocked(uint64_t now) {
    return latest && publishedAt && now >= publishedAt && now - publishedAt < 1000000000ull;
}

void glink_publish(id<MTLTexture> texture, uint32_t sequence) {
    // Keep the replaced image alive until after unlocking, so its final release
    // and any driver cleanup cannot block the display or controls inside the lock.
    __attribute__((objc_precise_lifetime)) id<MTLTexture> retired;
    os_unfair_lock_lock(&previewLock);
    uint64_t now = monotonicNS();
    if (!texture || !sequence || !freshLocked(now)) approved = false;
    retired = latest;
    latest = sequence && now ? texture : nil;
    frameSequence = latest ? sequence : 0;
    publishedAt = latest ? now : 0;
    os_unfair_lock_unlock(&previewLock);
    (void)retired;
}

void glink_clear_preview(void) {
    glink_publish(nil, 0);
}

// Both display ticks and the opt-in control check this deadline. Publication
// also checks the previous timestamp so a stalled stream cannot re-enable
// itself even if the presenter and UI were both asleep during the gap.
static void lockPreview(void) {
    os_unfair_lock_lock(&previewLock);
    if (latest && !freshLocked(monotonicNS())) {
        approved = false;
        latest = nil;
        publishedAt = 0;
        frameSequence = 0;
    }
}

id<MTLTexture> glink_acquire(uint32_t *sequence) {
    lockPreview();
    id<MTLTexture> image = approved ? latest : nil;
    if (sequence) *sequence = image ? frameSequence : 0;
    os_unfair_lock_unlock(&previewLock);
    return image;
}

void glink_preview_enable(int enabled) {
    lockPreview();
    approved = enabled && latest;
    os_unfair_lock_unlock(&previewLock);
}

int glink_preview_enabled(void) {
    lockPreview();
    bool enabled = approved;
    os_unfair_lock_unlock(&previewLock);
    return enabled;
}

int glink_preview_available(void) {
    lockPreview();
    bool available = latest != nil;
    os_unfair_lock_unlock(&previewLock);
    return available;
}
