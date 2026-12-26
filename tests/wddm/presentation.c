// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu_stats.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
int main(void) {
    glink_stats_scanout(10,10.004,0);
    glink_stats_scanout(10,10.012,2);
    glink_stats_scanout(10,10.029,1);
    glink_stats_scanout(10,10.050,0);
    glink_stats_scanout(10,0,1);
    glink_stats_scanout(10,NAN,0);
    glink_stats_scanout(10,9.90,0);
    GLDisplayStats s=glink_stats_snapshot();
    assert(s.direct_presented==5 && s.direct_dropped==2 && s.direct_coalesced==4);
    assert(s.direct_samples==4 && s.direct_latency_us==95000);
    assert(s.direct_late_8==3 && s.direct_late_16==2 && s.direct_late_33==1);
    assert(!s.submitted && !s.presented && !s.preview_presented);
    puts("WDDM display times: samples, stalls, coalesced flips, invalid and missing times passed");
}
