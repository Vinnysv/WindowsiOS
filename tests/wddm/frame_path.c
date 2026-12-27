// SPDX-License-Identifier: GPL-2.0-or-later
// A monitor driven by a display link that is told when to be done, with Windows
// flipping at its own rate and phase. Then the choice between the two paths.
#include "frame_path.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { double fps, delay_ms, worst_ms, uneven; double margin_ms; } Result;

/* latency: refreshes between a callback and the display it is for.
   draw_ms: from the end of the wait until the picture is ready. */
static Result run(int latency, double flip_hz, double jitter_ms, double draw_ms, int always_wait) {
    const double refresh = 1 / 60.0, lead = 0.0015; // the system's own work before a refresh
    HvLatch l;
    hv_latch_start(&l);
    srand(7);
    double flips[2] = {0.001, 0.001}; // the latest two, by time
    double next = 0.001, base = 0.001, shown_flip = 0, delay = 0, worst = 0;
    long number = 1, last_number = 0;
    long shown = 0, uneven = 0, last_at = 0, from = 3600, to = 60 * 180;
    double last_flip = 0;
    for (long k = 1; k < to; k++) {
        double now = k * refresh + 0.0003, deadline = (k + 1) * refresh - lead;
#define ADVANCE(t) while (next <= (t)) { flips[0] = flips[1]; flips[1] = next; number++; base += 1 / flip_hz; \
        next = base + jitter_ms / 1000 * (rand() / (double)RAND_MAX - 0.5); if (next <= flips[1]) next = flips[1] + 1e-5; }
        ADVANCE(now);
        int fresh = flips[1] != shown_flip;
        double had = flips[1], until = hv_latch_until(&l, now, deadline, fresh, had);
        if (always_wait) until = deadline - l.margin;
        assert(until >= now && until <= deadline + 1e-9);
        double at = now;
        if (until > now) {
            at = until;
            if (next < until) {
                if (hv_latch_takes_first(&l)) at = next;
                ADVANCE(at);
            }
        }
        if (flips[1] == shown_flip) continue;
        shown_flip = flips[1];
        if (!always_wait) hv_latch_took(&l, (uint64_t)(number - last_number - 1));
        last_number = number;
        double done = at + draw_ms / 1000;
        long target = k + latency, on = target;
        while (done > (on - latency + 1) * refresh - lead) on++;
        hv_latch_shown(&l, target * refresh, on * refresh, refresh);
        if (k > from) {
            double d = on * refresh - shown_flip;
            assert(d > 0);
            shown++; delay += d;
            if (d > worst) worst = d;
            /* A picture that stayed, or was skipped, against Windows' own pace. */
            if (shown > 1 && fabs((on - last_at) - (shown_flip - last_flip) * flip_hz) > 0.6) uneven++;
        }
        last_at = on; last_flip = shown_flip;
    }
    return (Result){shown / ((to - from) * refresh), 1000 * delay / shown, 1000 * worst, 100.0 * uneven / shown, l.margin * 1000};
}

/* Feed a trial with a path that takes this long and is late this often. */
static HvPathTrial decide(const double delay_ms[2], const double late[2]) {
    HvPathTrial t;
    hv_path_start(&t);
    double now = 10;
    double shown = 0;
    for (int i = 0; i < 5000 && !t.settled; i++) {
        uint32_t path = t.path;
        now += 1 / 60.0;
        int is_late = late[path] > 0 && i % (int)(1 / late[path]) == 0;
        shown = now + delay_ms[path] / 1000 + (is_late ? 1 / 60.0 : 0);
        hv_path_report(&t, path, now, shown);
        hv_path_report(&t, !path, now, now + 0.2); // a straggler from the other
    }
    assert(t.settled);
    return t;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int latency = 1; latency < 3; latency++)
        for (double hz = 59.7; hz < 60.5; hz += 0.6)
            for (double jitter = 0; jitter < 4; jitter += 1.5) {
                Result r = run(latency, hz, jitter, 1.0, 0), w = run(latency, hz, jitter, 1.0, 1);
                printf("link %d, Windows at %.1f Hz +-%.1f ms: %.1f FPS, %.1f ms, worst %.1f, uneven %.2f%% (always waiting %.2f%%)\n",
                       latency, hz, jitter / 2, r.fps, r.delay_ms, r.worst_ms, r.uneven, w.uneven);
                assert(r.fps > fmin(hz, 60) - 0.6);
                assert(r.delay_ms < latency * 1000 / 60.0 + 1);
                assert(r.worst_ms < latency * 1000 / 60.0 + 9);
                assert(r.uneven < 1.2 && r.uneven <= w.uneven + 0.6);
            }
    // Drawing takes longer than allowed for: the wait gets shorter, not the rate.
    Result slow = run(1, 60.3, 1, 6, 0);
    printf("slow drawing: %.1f FPS, %.1f ms, stops %.1f ms early\n", slow.fps, slow.delay_ms, slow.margin_ms);
    assert(slow.fps > 58.5 && slow.margin_ms > 5);
    // Games: slower and faster than the monitor. The newest picture is shown.
    Result game = run(1, 41, 6, 1, 0), fast = run(1, 144, 2, 1, 0);
    printf("41 FPS: %.1f FPS, %.1f ms; 144 FPS: %.1f FPS, %.1f ms\n", game.fps, game.delay_ms, fast.fps, fast.delay_ms);
    assert(game.fps > 40 && game.delay_ms < 18 && fast.fps > 59 && fast.delay_ms < 15);

    HvPathTrial t = decide((double[]){30, 14}, (double[]){0, 0});
    assert(t.path == HV_PATH_LINK && t.count[0] >= 200 && t.count[1] >= 200);
    t = decide((double[]){18, 31}, (double[]){0, 0});
    assert(t.path == HV_PATH_PUSH);
    t = decide((double[]){30, 28}, (double[]){0, 0.2}); // a little sooner, but it stutters
    assert(t.path == HV_PATH_PUSH && t.late[HV_PATH_LINK] > 20 && !t.late[HV_PATH_PUSH]);
    t = decide((double[]){30, 30}, (double[]){0, 0});
    assert(t.path == HV_PATH_LINK);
    hv_path_start(&t);
    hv_path_failed(&t, HV_PATH_LINK);
    assert(t.settled && t.path == HV_PATH_PUSH);
    for (int i = 0; i < 1000; i++) hv_path_report(&t, HV_PATH_PUSH, i, i + 0.02);
    assert(t.path == HV_PATH_PUSH);
    // Dropped frames count against a path, and never as a delay.
    hv_path_start(&t);
    for (int i = 0; i < 40; i++) hv_path_report(&t, HV_PATH_LINK, 1 + i / 60.0, 0);
    assert(!t.count[HV_PATH_LINK] && t.late[HV_PATH_LINK] == 40 - HV_PATH_SETTLE && hv_path_cost(&t, HV_PATH_LINK) > 1);
    puts("monitor paths: the faster one is kept");
    return 0;
}
