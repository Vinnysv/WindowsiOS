// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

// Process-wide, cumulative. Preview is a subset of all submissions and
// presentations. Count only real framebuffer upload bytes, including rows
// refreshed after resize, and exclude the separate guest resource protocol.
typedef struct GLDisplayStats {
    uint64_t upload_bytes;
    uint64_t upload_frames;
    uint64_t submitted;
    uint64_t presented;
    uint64_t preview_submitted;
    uint64_t preview_presented;
    uint64_t late_intervals;
    uint64_t present_intervals;
    uint64_t interval_us;
    uint64_t missing_present_time;
    uint64_t direct_presented;
    uint64_t direct_dropped;
    uint64_t direct_coalesced;
    uint64_t direct_late_8;
    uint64_t direct_late_16;
    uint64_t direct_late_33;
    uint64_t direct_latency_us;
    uint64_t direct_samples;
} GLDisplayStats;

#ifdef __cplusplus
extern "C" {
#endif
void glink_stats_submitted(uint64_t uploaded_bytes, int preview);
void glink_stats_presented(double presented_time, int preview);
void glink_stats_scanout(double published, double presented, uint64_t skipped);
GLDisplayStats glink_stats_snapshot(void);
#ifdef __cplusplus
}
#endif
