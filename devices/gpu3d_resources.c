// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <errno.h>
#include <string.h>

/* The Windows device allocates sequential IDs. Probe the natural slot first
   on the hot lookup path. A deleted slot can precede a colliding ID. */
Hv3Resource *hv3_resource(Hv3 *g, uint32_t id) {
    if (!g || !id) return NULL;
    for (unsigned i = 0; i < H3_MAX_RES; ++i) {
        Hv3Resource *r = &g->resources[(id + i) % H3_MAX_RES];
        if (r->id == id) return r;
    }
    return NULL;
}

static Hv3Resource *reserve_free(Hv3 *g, uint32_t id) {
    for (unsigned i = 0; i < H3_MAX_RES; ++i) {
        Hv3Resource *r = &g->resources[(id + i) % H3_MAX_RES];
        if (!r->id) {
            *r = (Hv3Resource){.id = id};
            return r;
        }
    }
    return NULL;
}

Hv3Resource *hv3_new_resource(Hv3 *g, uint32_t id) {
    if (!g || !id || hv3_resource(g, id)) return NULL;
    return reserve_free(g, id);
}

static void detach(Hv3 *g, Hv3Resource *r) {
    /* virgl keeps the original vector until detach. WDDM may send just
       UNREF with the last paging buffer still attached. */
    struct iovec *iov = NULL;
    int count = 0;
    g->api.resource_detach_iov(r->id, &iov, &count);
    hv3_free_backing(g, r);
}

void hv3_drop_resource(Hv3 *g, Hv3Resource *r) {
    if (!g || !r || !r->id || !g->api.resource_unref ||
        (r->iov && !g->api.resource_detach_iov)) return;
    hv3_forget_view(g,r->id);
    if (g->scanout_id == r->id) hv3_clear_scanout(g);
    if (r->mapping) {
        hv3_unmap(g, r);
        if (r->mapping) return; /* do not unref a still-reachable host page */
    }
    if (r->iov) detach(g, r);
    g->api.resource_unref(r->id);
    *r = (Hv3Resource){0};
}

/* VirtIO 2D color formats use 32 bits per pixel. Other VirGL texture
   formats are charged conservatively at the largest component width.
   The budget is in addition to guest backing and mapped blob storage.
   Check every factor before multiplying, including mip and sample counts. */
static int color32(uint32_t format) {
    switch (format) {
    case 1: case 2: case 3: case 4: case 8: case 67: case 68: case 121: case 134:
        return 1;
    default:
        return 0;
    }
}

static uint64_t estimate(const struct virgl_renderer_resource_create_args *a) {
    if (!a->width || !a->height || !a->depth || a->target > 8 || a->format > 480 ||
        a->flags & ~7u || a->array_size > 2048 || a->last_level > 14 ||
        a->nr_samples > 16 || (a->nr_samples & (a->nr_samples - 1))) return 0;
    if (!a->target) {
        if (a->height != 1 || a->depth != 1 || a->array_size > 1 || a->last_level ||
            a->nr_samples > 1) return 0;
        return a->width;
    }
    if (!a->format || a->width > 16384 || a->height > 16384 || a->depth > 2048)
        return 0;
    uint64_t bytes = 0;
    uint32_t width = a->width, height = a->height, depth = a->depth;
    uint64_t pixel = color32(a->format) ? 4 : 32;
    pixel *= a->array_size ? a->array_size : 1;
    pixel *= a->nr_samples ? a->nr_samples : 1;
    for (unsigned level = 0; level <= a->last_level; ++level) {
        uint64_t area = (uint64_t)width * height * depth;
        if (area > (H3_BAR_SIZE - bytes) / pixel) return 0;
        bytes += area * pixel;
        if (width > 1) width >>= 1;
        if (height > 1) height >>= 1;
        if (depth > 1) depth >>= 1;
    }
    return bytes;
}

static uint32_t create(Hv3 *g, struct virgl_renderer_resource_create_args *a) {
    if (!g->api.resource_create) return H3_ERR;
    uint64_t bytes = estimate(a);
    if (!bytes) return H3_PARAM;
    /* Check namespace uniqueness in the same pass as accounting. */
    uint64_t left = H3_BAR_SIZE;
    for (unsigned i = 0; i < H3_MAX_RES; ++i) {
        const Hv3Resource *r = &g->resources[i];
        if (r->id == a->handle) return H3_RES;
        if (!r->id || r->blob_mem) continue;
        if (r->size > left) return H3_NOMEM;
        left -= r->size;
    }
    if (bytes > left) return H3_NOMEM;
    Hv3Resource *r = reserve_free(g, a->handle);
    if (!r) return H3_NOMEM;
    int rc = g->api.resource_create(a, NULL, 0);
    if (rc) {
        *r = (Hv3Resource){0};
        return rc == ENOMEM || rc == -ENOMEM ? H3_NOMEM : H3_PARAM;
    }
    r->width = a->width;
    r->height = a->height;
    r->depth = a->depth;
    r->format = a->format;
    r->size = bytes;
    return H3_OK;
}

H3_CMD(hv3_resource_cmd) {
    (void)out;
    if (!len) return H3_PARAM;
    *len = 0;
    Hv3Header hdr;
    if (!g || !cmd || size < sizeof hdr + 8 || size > H3_MAX_CMD) return H3_PARAM;
    memcpy(&hdr, cmd, sizeof hdr);
    const uint8_t *body = cmd + sizeof hdr;
    uint32_t id, count;
    memcpy(&id, body, 4);
    memcpy(&count, body + 4, 4);
    if (!id) return H3_RES;
    if (hdr.op == 0x0101 || hdr.op == 0x0204) {
        struct virgl_renderer_resource_create_args a = {0};
        if (hdr.op == 0x0101) {
            if (size != sizeof hdr + 16 || !color32(count)) return H3_PARAM;
            a.handle = id;
            a.target = 2; /* PIPE_TEXTURE_2D */
            a.format = count;
            a.bind = VIRGL_RES_BIND_RENDER_TARGET;
            a.depth = a.array_size = 1;
            a.flags = 1; /* VIRGL_RESOURCE_Y_0_TOP */
            memcpy(&a.width, body + 8, 4);
            memcpy(&a.height, body + 12, 4);
        } else {
            /* The command's final u32 is padding, absent from the API. */
            _Static_assert(sizeof a == 44, "virgl create ABI");
            if (size != sizeof hdr + sizeof a + 4) return H3_PARAM;
            memcpy(&a, body, sizeof a);
        }
        return create(g, &a);
    }
    Hv3Resource *r = hv3_resource(g, id);
    if (!r) return H3_RES;
    switch (hdr.op) {
    case 0x0102: /* UNREF */
        if (size != sizeof hdr + 8) return H3_PARAM;
        hv3_drop_resource(g, r);
        return r->id ? H3_ERR : H3_OK;
    case 0x0106: { /* ATTACH_BACKING */
        if (!count || r->iov || size != sizeof hdr + 8 + 16ull * count) return H3_PARAM;
        if (!g->api.resource_attach_iov || !g->api.resource_detach_iov) return H3_ERR;
        if (hv3_backing(g, r, body + 8, count)) return H3_PARAM;
        int rc = g->api.resource_attach_iov(id, r->iov, r->niov);
        if (!rc) return H3_OK;
        hv3_free_backing(g, r);
        return rc == ENOMEM || rc == -ENOMEM ? H3_NOMEM : H3_ERR;
    }
    case 0x0107: /* DETACH_BACKING */
        if (size != sizeof hdr + 8 || !r->iov) return H3_PARAM;
        if (!g->api.resource_detach_iov) return H3_ERR;
        detach(g, r);
        return H3_OK;
    default:
        return H3_ERR;
    }
}
