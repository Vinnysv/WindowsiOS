// SPDX-License-Identifier: GPL-2.0-or-later
// Windows flips slightly faster than the monitor refreshes, which is the case
// that fills a queue. Check the rate shown and the delay of each picture.
#include "frame_queue.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

typedef struct { double fps, delay_ms; uint32_t depth; } Result;

// extra: whole refreshes between the one that picks a frame up and its display
static Result run(int extra, double callback_ms, double flip_hz, double copy_ms) {
    HvFrameQueue q = {0};
    struct { double sent, flip; uint64_t ticket; long shown; } f[8] = {{0}};
    const double refresh = 1000 / 60.0, step = 0.05;
    double next_flip = 1, flip = -1, taken = -1, delay = 0;
    long last = -1, shown = 0;
    for (long i = 0; i < 800000; i++) { // 40 s
        double now = i * step;
        // The desktop rests for 121 ms now and then, and resumes at any phase.
        if (i % 30011 < 2420) next_flip = now + step;
        else if (now >= next_flip) { flip = next_flip; next_flip += 1000 / flip_hz; }
        for (int k = 0; k < 8; k++)
            if (f[k].sent && now >= f[k].shown * refresh + callback_ms) {
                assert(hv_frames_shown(&q, f[k].ticket, (uint32_t)((now - f[k].sent) * 1000)));
                if (now > 30000) { shown++; delay += f[k].shown * refresh - f[k].flip; }
                f[k].sent = 0;
            }
        if (flip > taken && hv_frames_waiting(&q) < hv_frames_depth(&q)) {
            int k = 0;
            while (f[k].sent) k++;
            long at = (long)((now + (now > 20000 ? copy_ms : 3)) / refresh) + 1 + extra; // GPU copy and deadline
            if (at <= last) at = last + 1;
            last = at;
            f[k].sent = now; f[k].flip = taken = flip; f[k].shown = at;
            f[k].ticket = hv_frames_submit(&q);
            assert(hv_frames_waiting(&q) <= 3);
        }
    }
    return (Result){shown / 10.0 / (1 - 2420 / 30011.0), delay / shown, hv_frames_depth(&q)};
}

static HvFrameQueue shared;
static void *churn(void *arg) {
    for (int i = 0; i < 200000; i++) {
        uint64_t t = hv_frames_submit(&shared);
        if (arg && i % 1000 == 0) hv_frames_reset(&shared);
        hv_frames_shown(&shared, t, 20000);
    }
    return NULL;
}

int main(void) {
    HvFrameQueue q = {0};
    uint64_t a = hv_frames_submit(&q), b = hv_frames_submit(&q);
    assert(hv_frames_waiting(&q) == 2 && hv_frames_depth(&q) == 2);
    hv_frames_reset(&q); // another layer: neither report may count
    uint64_t c = hv_frames_submit(&q);
    assert(!hv_frames_shown(&q, a, 1) && !hv_frames_shown(&q, b, 1) && hv_frames_waiting(&q) == 1);
    assert(hv_frames_shown(&q, c, 0) && !hv_frames_shown(&q, c, 0) && !hv_frames_waiting(&q));

    for (int extra = 0; extra < 3; extra++)
        for (double callback = 0.5; callback < 9; callback += 4) {
            Result r = run(extra, callback, 60.3, 3);
            printf("extra refreshes %d, callback %.1f ms: %.1f FPS, %.1f ms, depth %u\n",
                   extra, callback, r.fps, r.delay_ms, r.depth);
            assert(r.fps > 58 && r.depth == (extra < 2 ? 2u : 3u));
            // The path adds what it must, plus the age of the latest picture.
            assert(r.delay_ms < (extra + 2) * 1000 / 60.0);
            // A game starts to load the GPU, and copies take most of a refresh.
            r = run(extra, callback, 60.3, 15);
            printf("  slow copies: %.1f FPS, %.1f ms, depth %u\n", r.fps, r.delay_ms, r.depth);
            if (extra < 2) assert(r.fps > 58);
        }
    // Flips slower than the monitor never wait for each other.
    Result slow = run(1, 2, 40, 3);
    assert(slow.fps > 38 && slow.delay_ms < 40);

    pthread_t t[4];
    for (int i = 0; i < 4; i++) assert(!pthread_create(&t[i], NULL, churn, i ? NULL : &shared));
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    hv_frames_reset(&shared);
    assert(!hv_frames_waiting(&shared));
    puts("monitor queue: 60 FPS with the shortest delay, stale reports ignored");
}
