// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    CTX_CREATE = 0x0200, CTX_DESTROY, CTX_ATTACH, CTX_DETACH,
    SUBMIT_3D = 0x0207,
    FLAG_FENCE = 1, FLAG_RING = 2, TIMELINES = 64, NAME_BYTES = 64
};
_Static_assert(sizeof(Hv3Header) == 24, "VirtIO GPU control header");

Hv3Context *hv3_context(Hv3 *g, uint32_t id) {
    if (!id) return NULL;
    for (unsigned i = 0; i < H3_MAX_CTX; ++i)
        if (g->contexts[i].id == id) return &g->contexts[i];
    return NULL;
}

static int has_cap(const Hv3 *g, uint32_t id) {
    for (unsigned i = 0; i < g->ncaps; ++i)
        if (g->caps[i].id == id) return 1;
    return 0;
}

static uint32_t create_context(Hv3 *g, uint32_t id, const uint8_t *body) {
    uint32_t nlen, cap;
    memcpy(&nlen, body, 4);
    memcpy(&cap, body + 4, 4);
    if (nlen > NAME_BYTES || (cap & ~VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK))
        return H3_PARAM;
    // Legacy context_init=0 selects the default VirGL context. WDDM
    // explicitly selects a capset for both primary and shadow contexts.
    if (!cap) cap = has_cap(g, 2) ? 2 : 1;
    if (!has_cap(g, cap)) return H3_PARAM;
    unsigned slot = 0;
    while (slot < H3_MAX_CTX && g->contexts[slot].id) ++slot;
    if (slot == H3_MAX_CTX) return H3_NOMEM;
    char name[NAME_BYTES + 1];
    memcpy(name, body + 8, nlen);
    name[nlen] = '\0';
    int rc = g->api.context_create_with_flags(id, cap, nlen, name);
    if (rc) return rc == ENOMEM || rc == -ENOMEM ? H3_NOMEM : H3_ERR;
    g->contexts[slot] = (Hv3Context){.id = id, .cap = cap};
    return H3_OK;
}

H3_CMD(hv3_context_cmd) {
    (void)out;
    *len = 0;
    Hv3Header h;
    if (!cmd || size < sizeof h || size > H3_MAX_CMD) return H3_PARAM;
    memcpy(&h, cmd, sizeof h);
    if (!h.ctx || h.ctx > INT_MAX) return H3_CTX;
    if ((h.flags & ~(FLAG_FENCE | FLAG_RING)) ||
        ((h.flags & FLAG_RING) && (!(h.flags & FLAG_FENCE) || (h.ring & 255) >= TIMELINES)))
        return H3_PARAM;

    const uint8_t *body = cmd + sizeof h;
    const uint32_t bytes = size - sizeof h;
    Hv3Context *ctx = hv3_context(g, h.ctx);
    if (h.op == CTX_CREATE) {
        if (bytes != 8 + NAME_BYTES) return H3_PARAM;
        if (ctx) return H3_CTX;
        return create_context(g, h.ctx, body);
    }
    if (!ctx) return H3_CTX;
    switch (h.op) {
    case CTX_DESTROY:
        if (bytes || (h.flags & FLAG_RING)) return H3_PARAM;
        hv3_cancel_context(g, h.ctx);
        g->api.context_destroy(h.ctx);
        *ctx = (Hv3Context){0};
        return H3_OK;
    case CTX_ATTACH:
    case CTX_DETACH: {
        if (bytes != 8) return H3_PARAM;
        uint32_t id;
        memcpy(&id, body, 4);
        if (!id || id > INT_MAX || !hv3_resource(g, id)) return H3_RES;
        if (h.op == CTX_ATTACH) g->api.ctx_attach_resource((int)h.ctx, (int)id);
        else g->api.ctx_detach_resource((int)h.ctx, (int)id);
        return H3_OK;
    }
    case SUBMIT_3D: {
        if (bytes < 8) return H3_PARAM;
        uint32_t payload;
        memcpy(&payload, body, 4);
        if ((payload & 3) || payload != bytes - 8) return H3_PARAM;
        // Windows uses an empty fenced submit to wait for a presentation
        // event. The queue layer must still issue its per-ring fence.
        if (!payload) return H3_OK;
        // The queue already snapshots the guest descriptors. The renderer
        // requires dword alignment and does not modify the command stream.
        const void *data = body + 8;
        void *copy = NULL;
        if ((uintptr_t)data & 3) {
            copy = malloc(payload);
            if (!copy) return H3_NOMEM;
            data = memcpy(copy, data, payload);
        }
        int rc = g->api.submit_cmd((void *)data, (int)h.ctx, (int)(payload / 4));
        free(copy);
        return rc == 0 ? H3_OK : H3_ERR;
    }
    default:
        return H3_PARAM;
    }
}
