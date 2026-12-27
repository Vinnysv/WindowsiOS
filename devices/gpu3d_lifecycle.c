// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The caller selects the accelerated device and publishes its PCI capabilities
   only after this returns a live backend. Renderer initialization and cleanup
   can invoke callbacks, so fence storage surrounds the runtime's lifetime. */
Hv3 *hv3_start(HvVirtio *v, HvFbDisplay *display) {
    if (!v || !v->m || !display) return NULL;
    Hv3 *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->v = v;
    g->display = display;

    if (hv3_fences_init(g)) goto fail;
    if (hv3_runtime_init(g)) goto close_fences;
    /* The bootstrap EGL context is current on this thread. */
    if (hv3_discover(g) || !g->ncaps || g->ncaps > H3_CAPSETS) goto close_runtime;
    if (hv3_aperture_init(g)) goto close_runtime;
    // Secure space for the boot desktop before Windows brings up multiple
    // Direct3D clients. Actual pages are touched only on the fallback path.
    g->scanout_scratch = malloc(4u<<20);
    if (g->scanout_scratch) g->scanout_capacity = 4u<<20;
    hv3_egl_unbind(g);
    return g;

close_runtime:
    hv3_runtime_close(g);
close_fences:
    hv3_fences_close(g);
fail:
    free(g);
    return NULL;
}

/* The queue's lock serializes reset against command submission. Revoke CPU
   access before dropping the renderer's mappings. Even a failed EGL bind
   must disconnect every aperture page. Keep the map metadata in that case
   for the final shutdown attempt. */
static int revoke_mappings(Hv3 *g, int bound) {
    int failed = 0;
    for (size_t i = 0; i < H3_MAX_RES; ++i) {
        Hv3Resource *r = &g->resources[i];
        if (!r->mapping) continue;
        if (!bound) hv3_aperture_unmap(g, r->id);
        else if (hv3_unmap(g, r)) failed = 1;
    }
    return failed;
}

/* virgl retains pointers to guest backing descriptors until the resources
   themselves are destroyed. The renderer reset/cleanup must run first. */
static void release_backings(Hv3 *g) {
    for (size_t i = 0; i < H3_MAX_RES; ++i) {
        Hv3Resource *r = &g->resources[i];
        if (r->iov) hv3_free_backing(g, r);
    }
    memset(g->resources, 0, sizeof g->resources);
    memset(g->contexts, 0, sizeof g->contexts);
    g->backing_bytes = 0;
}

void hv3_reset(Hv3 *g) {
    if (!g || !g->ncaps) return;
    hv3_fences_reset(g);
    int bound = hv3_egl_bind(g) == 0;
    hv3_clear_scanout(g);
    int failed = revoke_mappings(g, bound);
    if (bound) {
        g->api.reset();
        release_backings(g);
        hv3_egl_unbind(g);
    }
    if (!bound || failed) {
        /* Reset already cleared negotiated driver_features. Keep the
           original 2D device available until the VM is recreated. */
        g->ncaps = 0;
        g->v->features &= ~((1ull << 0) | (1ull << 3) | (1ull << 4));
        memset(g->v->config + 12, 0, sizeof(uint32_t));
        ++g->errors;
        fprintf(stderr, "winvm: 3D reset failed, reverting to 2D\n");
    }
}

void hv3_stop(Hv3 *g) {
    if (!g) return;
    hv3_fences_reset(g);
    int bound = hv3_egl_bind(g) == 0;
    hv3_display_close(g);
    if (revoke_mappings(g, bound) || !bound)
        fprintf(stderr, "winvm: renderer unavailable or unmap failed during 3D shutdown\n");
    hv3_aperture_close(g);
    hv3_runtime_close(g);
    release_backings(g);
    hv3_fences_close(g);
    free(g->scanout_scratch);
    free(g);
}
