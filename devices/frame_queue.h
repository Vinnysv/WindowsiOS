/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HV_FRAME_QUEUE_H
#define HV_FRAME_QUEUE_H
#include <stdatomic.h>
#include <stdint.h>

/* Frames handed to a monitor that it has not reported as shown.
 *
 * Every frame waiting there adds a refresh of delay, but too few of them leave
 * refreshes empty. Two are enough if a frame can be reported within two
 * refreshes of its submission. Some display paths and a loaded GPU take longer
 * and need three, all a Metal layer has. The best of each few reports tells. */
typedef struct {
    /* Waiting frames in the low half. The high half names the run, so a late
       report from before a reset cannot free a place in this one. */
    _Atomic uint64_t state;
    _Atomic uint32_t slow, count; /* of the reports being collected */
    _Atomic uint32_t three;       /* the last lot was slow throughout */
} HvFrameQueue;

enum { HV_REFRESH_US = 16667, HV_FRAME_SPARE_US = 4000, HV_FRAME_REPORTS = 16 };
extern _Atomic uint32_t hv_monitor_depth; /* latest, for diagnostics */

static inline uint32_t hv_frames_waiting(HvFrameQueue *q) {
    return (uint32_t)atomic_load(&q->state);
}

static inline uint32_t hv_frames_depth(HvFrameQueue *q) {
    return atomic_load(&q->three) ? 3 : 2;
}

static inline void hv_frames_reset(HvFrameQueue *q) {
    uint64_t old = atomic_load(&q->state);
    while (!atomic_compare_exchange_weak(&q->state, &old, ((old >> 32) + 1) << 32)) {}
}

/* Returns a ticket for hv_frames_shown: the run and the frames ahead. */
static inline uint64_t hv_frames_submit(HvFrameQueue *q) {
    return atomic_fetch_add(&q->state, 1);
}

static inline void hv_frames_measure(HvFrameQueue *q, uint32_t ahead, uint32_t trip_us) {
    if (!trip_us || trip_us > 200000 || ahead > 1) return;
    /* Behind another frame, a trip includes that frame's whole refresh. */
    uint32_t limit = 2 * HV_REFRESH_US + (ahead ? HV_FRAME_SPARE_US : -HV_FRAME_SPARE_US);
    if (trip_us > limit) atomic_fetch_add(&q->slow, 1);
    if (atomic_fetch_add(&q->count, 1) + 1 < HV_FRAME_REPORTS) return;
    atomic_store(&q->count, 0);
    atomic_store(&q->three, atomic_exchange(&q->slow, 0) >= HV_FRAME_REPORTS);
}

/* A trip of zero carries no measurement. Returns whether a place was freed. */
static inline int hv_frames_shown(HvFrameQueue *q, uint64_t ticket, uint32_t trip_us) {
    uint64_t old = atomic_load(&q->state);
    do {
        if (old >> 32 != ticket >> 32 || !(uint32_t)old) return 0;
    } while (!atomic_compare_exchange_weak(&q->state, &old, old - 1));
    hv_frames_measure(q, (uint32_t)ticket, trip_us);
    return 1;
}
#endif
