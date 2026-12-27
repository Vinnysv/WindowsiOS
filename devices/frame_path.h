/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HV_FRAME_PATH_H
#define HV_FRAME_PATH_H
#include <stdint.h>

/* Two ways to put a Windows frame on a monitor.
 *
 * Push: present each flip as it arrives. The system adds what it needs, two
 * refreshes when it composites. Link: a Metal display link that asks for one
 * refresh of delay, and hands out a drawable with the time it must be done by.
 * Which is faster depends on the monitor and on what the system does for it,
 * and it does not say. So use each for a while and keep the better one. */
enum { HV_PATH_PUSH, HV_PATH_LINK };
enum { HV_PATH_TURNS = 4, HV_PATH_SETTLE = 10, HV_PATH_SAMPLES = 120 };

typedef struct {
    uint32_t settled, path;      /* path: the one in use */
    uint32_t turn, seen;         /* of the trial, and frames in this turn */
    uint32_t count[2], late[2];
    double delay[2];             /* sums, in seconds */
    double shown, published;     /* the frame before */
} HvPathTrial;

static inline void hv_path_start(HvPathTrial *t) { *t = (HvPathTrial){.path = HV_PATH_LINK}; }

/* What a frame costs on average: its delay, and two refreshes for each one that
   left the previous on the screen for longer than Windows did. */
static inline double hv_path_cost(const HvPathTrial *t, int path) {
    if (!t->count[path]) return 1e9;
    return (t->delay[path] + t->late[path] / 30.0) / t->count[path];
}

/* It cannot be used here. */
static inline void hv_path_failed(HvPathTrial *t, uint32_t path) {
    if (t->path == path) t->path = !path;
    t->settled = 1;
}

/* A new flip reached the screen; shown is 0 if it was dropped. */
static inline void hv_path_report(HvPathTrial *t, uint32_t path, double published, double shown) {
    if (path != t->path) return; /* from before a turn ended */
    double was = t->published, before = t->shown;
    t->published = published;
    if (shown > 0) t->shown = shown;
    if (t->seen++ < HV_PATH_SETTLE) return;
    if (shown > 0 && (shown < published || shown - published > 0.25)) return;
    int late = shown <= 0 || (before > 0 && published - was < 0.025 && shown - before > 0.025);
    if (shown > 0) {
        t->count[path]++;
        t->delay[path] += shown - published;
    }
    t->late[path] += late;
    if (t->settled || t->seen < HV_PATH_SETTLE + HV_PATH_SAMPLES) return;
    t->seen = 0;
    t->shown = t->published = 0;
    if (++t->turn < HV_PATH_TURNS) {
        t->path = !path;
        return;
    }
    t->settled = 1;
    t->path = hv_path_cost(t, HV_PATH_LINK) <= hv_path_cost(t, HV_PATH_PUSH) + 0.0005 ? HV_PATH_LINK : HV_PATH_PUSH;
}

/* The link's callback comes at the start of a refresh. What is drawn just
 * before the deadline is shown as soon as what is drawn right away, so wait
 * for the newest picture. */
typedef struct {
    double margin;  /* before the deadline: time to draw */
    double limit;   /* when the last refresh stopped waiting */
    uint32_t good;
    uint32_t recent, fast; /* refreshes: since a picture was skipped, and left of taking Windows to be the faster */
} HvLatch;

static inline void hv_latch_start(HvLatch *l) { *l = (HvLatch){.margin = 0.004}; }

/* Until when to wait for a newer picture than the one there is; now if not at
 * all. fresh: that one was not shown yet. If it came too late for the last
 * refresh, or nearly so, Windows flips about when the wait ends. Showing it now
 * is steady, where waiting would skip a picture or repeat one at random. Not
 * when Windows is faster than the monitor: then the last one is the newest. */
static inline double hv_latch_until(HvLatch *l, double now, double deadline, int fresh, double published) {
    double before = l->limit, limit = deadline - l->margin;
    if (limit > now + 0.015) limit = now + 0.015; // the next callback is not to wait
    l->limit = limit > now ? limit : now;
    if (l->recent) l->recent--;
    if (l->fast) l->fast--;
    if (fresh && !l->fast && before > 0 && published > before - 0.002) return now;
    return l->limit;
}

/* The one taken came after so many that were not. */
static inline void hv_latch_took(HvLatch *l, uint64_t skipped) {
    if (!skipped) return;
    if (l->recent) l->fast = 8;
    l->recent = 8;
}

/* A newer picture ends the wait, unless another can be expected in time. */
static inline int hv_latch_takes_first(const HvLatch *l) { return !l->fast; }

/* When it was to be on the screen and when it was (0: never). */
static inline void hv_latch_shown(HvLatch *l, double target, double shown, double refresh) {
    if (shown <= 0 || shown > target + refresh / 2) {
        l->margin = l->margin < 0.009 ? l->margin + 0.001 : 0.010;
        l->good = 0;
    } else if (++l->good >= 240) {
        l->margin = l->margin > 0.0028 ? l->margin - 0.0003 : 0.0025;
        l->good = 0;
    }
}

/* For diagnostics: settled, path, then for each path its frames, late ones and
 * mean delay in us, and the margin in us. */
enum { HV_PATH_STATS = 9 };
void hv_fb_metal_path_stats(uint32_t out[HV_PATH_STATS]);
#endif
