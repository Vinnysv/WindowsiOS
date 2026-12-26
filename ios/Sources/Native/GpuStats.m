// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu_stats.h"
#include <math.h>
#include <pthread.h>

// Timer ticks, Metal callbacks and the diagnostics queue may race. Take
// one consistent snapshot and never hold this lock while calling Metal.
static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
static GLDisplayStats totals;
static double last_time;
static int last_preview;

void glink_stats_submitted(uint64_t uploaded_bytes, int preview) {
    pthread_mutex_lock(&stats_lock);
    ++totals.submitted;
    totals.preview_submitted += !!preview;
    totals.upload_bytes += uploaded_bytes;
    totals.upload_frames += uploaded_bytes != 0;
    pthread_mutex_unlock(&stats_lock);
}

void glink_stats_presented(double presented_time, int preview) {
    pthread_mutex_lock(&stats_lock);
    if (!isfinite(presented_time) || presented_time <= 0) {
        ++totals.missing_present_time;
        last_time = 0;
    } else {
        ++totals.presented;
        totals.preview_presented += !!preview;
        // Use the actual drawable time in seconds, not callback latency.
        // Ignore reordered intervals, transitions, and long idle gaps.
        if (presented_time > last_time) {
            double elapsed = presented_time - last_time;
            if (last_time > 0 && last_preview == !!preview && elapsed <= 0.250) {
                uint64_t micros = (uint64_t)(elapsed * 1e6 + 0.5);
                totals.interval_us += micros;
                ++totals.present_intervals;
                totals.late_intervals += micros > 33334;
            }
            last_time = presented_time;
            last_preview = !!preview;
        }
    }
    pthread_mutex_unlock(&stats_lock);
}

GLDisplayStats glink_stats_snapshot(void) {
    pthread_mutex_lock(&stats_lock);
    GLDisplayStats value = totals;
    pthread_mutex_unlock(&stats_lock);
    return value;
}
