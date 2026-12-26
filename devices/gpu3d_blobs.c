// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>

enum {
    H3_CREATE_BLOB = 0x010c,
    H3_MAP_BLOB = 0x0208,
    H3_UNMAP_BLOB = 0x0209,
    H3_WDDM_PINNED = 8, /* guest residency hint, not a virglrenderer flag */
    H3_BLOB_FLAGS = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE |
                    VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE |
                    VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE
};

typedef struct {
    Hv3Header header;
    uint32_t id, mem, flags, entries;
    uint64_t blob_id, bytes;
} BlobCreate;

typedef struct {
    Hv3Header header;
    uint32_t id, padding;
    uint64_t offset;
} BlobMap;

_Static_assert(sizeof(BlobCreate) == 56 && sizeof(BlobMap) == 40, "VirtIO GPU blob request layout");

static uint32_t create_blob(Hv3 *g, const uint8_t *cmd, uint32_t size) {
    BlobCreate c;
    if (size < sizeof c) return H3_PARAM;
    memcpy(&c, cmd, sizeof c);
    if (!c.id || hv3_resource(g, c.id)) return H3_RES;
    if (!c.bytes || c.bytes > H3_BAR_SIZE || c.flags & ~(H3_BLOB_FLAGS | H3_WDDM_PINNED) ||
        sizeof c + 16ull * c.entries != size) return H3_PARAM;
    if (c.mem != VIRGL_RENDERER_BLOB_MEM_GUEST &&
        c.mem != VIRGL_RENDERER_BLOB_MEM_HOST3D &&
        c.mem != VIRGL_RENDERER_BLOB_MEM_HOST3D_GUEST) return H3_PARAM;
    if ((c.mem == VIRGL_RENDERER_BLOB_MEM_HOST3D) != (c.entries == 0)) return H3_PARAM;
    if (c.mem != VIRGL_RENDERER_BLOB_MEM_GUEST && !hv3_context(g, c.header.ctx)) return H3_CTX;
    if (!g->api.resource_create_blob) return H3_ERR;

    /* Bound the renderer's aggregate blob requests, including blobs that
       have no guest backing and have never been mapped into BAR2. */
    uint64_t room = H3_BAR_SIZE - c.bytes;
    for (unsigned i = 0; i < H3_MAX_RES; ++i) {
        Hv3Resource *other = &g->resources[i];
        if (!other->id || !other->blob_mem) continue;
        if (other->size > room) return H3_NOMEM;
        room -= other->size;
    }
    Hv3Resource *r = hv3_new_resource(g, c.id);
    if (!r) return H3_NOMEM;
    r->size = c.bytes;
    r->blob_mem = c.mem;
    r->blob_flags = c.flags & H3_BLOB_FLAGS;
    uint32_t status = H3_PARAM;
    if (c.entries) {
        if (hv3_backing(g, r, cmd + sizeof c, c.entries)) goto rollback;
        uint64_t total = 0;
        for (uint32_t i = 0; i < r->niov; ++i) total += r->iov[i].iov_len;
        if (total < r->size) goto rollback;
    }
    /* The renderer keeps the iovec pointer until detach or unref. */
    struct virgl_renderer_resource_create_blob_args args = {
        .res_handle = c.id, .ctx_id = c.header.ctx, .blob_mem = c.mem,
        .blob_flags = r->blob_flags, .blob_id = c.blob_id, .size = c.bytes,
        .iovecs = r->iov, .num_iovs = r->niov
    };
    int rc = g->api.resource_create_blob(&args);
    if (!rc) return H3_OK;
    status = rc == ENOMEM || rc == -ENOMEM ? H3_NOMEM : H3_ERR;
rollback:
    hv3_free_backing(g, r);
    *r = (Hv3Resource){0};
    return status;
}

int hv3_unmap(Hv3 *g, Hv3Resource *r) {
    if (!r->mapping) return 0;
    /* WDDM may unref a mapped resource without an explicit UNMAP. Revoke
       its BAR pages and drain users before virgl releases host storage.
       An unmap error must never leave a stale pointer reachable. */
    hv3_aperture_unmap(g, r->id);
    r->mapping = NULL;
    r->offset = 0;
    return g->api.resource_unmap ? g->api.resource_unmap(r->id) : -1;
}

H3_CMD(hv3_blob_cmd) {
    if (!len) return H3_PARAM;
    uint32_t capacity = *len;
    *len = 0;
    if (!g || !cmd || size < sizeof(Hv3Header) || size > H3_MAX_CMD) return H3_PARAM;
    BlobMap req = {0};
    memcpy(&req, cmd, sizeof req.header);
    if (req.header.op == H3_CREATE_BLOB) return create_blob(g, cmd, size);
    if (req.header.op != H3_MAP_BLOB && req.header.op != H3_UNMAP_BLOB) return H3_PARAM;
    if (size != (req.header.op == H3_MAP_BLOB ? sizeof req : offsetof(BlobMap, offset))) return H3_PARAM;
    memcpy(&req, cmd, size);
    Hv3Resource *r = hv3_resource(g, req.id);
    if (!r || !r->blob_mem) return H3_RES;
    /* The consumer of a shared allocation need not be its creator. */
    if (req.header.op == H3_UNMAP_BLOB) return hv3_unmap(g, r) ? H3_ERR : H3_OK;
    uint32_t result[2] = {0};
    if (!out || capacity < sizeof result || !(r->blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) ||
        (req.offset & 4095u) || req.offset >= H3_BAR_SIZE || !r->size ||
        r->size > H3_BAR_SIZE - req.offset || r->mapping) return H3_PARAM;
    if (!g->api.resource_get_map_info || !g->api.resource_map || !g->api.resource_unmap ||
        g->api.resource_get_map_info(r->id, result)) return H3_ERR;
    result[0] &= VIRGL_RENDERER_MAP_CACHE_MASK;
    if (result[0] == VIRGL_RENDERER_MAP_CACHE_NONE || result[0] > VIRGL_RENDERER_MAP_CACHE_WC)
        return H3_ERR;
    void *host = NULL;
    uint64_t mapped = 0;
    if (g->api.resource_map(r->id, &host, &mapped)) return H3_ERR;
    /* Publish exactly the requested length. Host allocation padding and
       the tail of a partial 4 KiB guest page are not part of this blob. */
    if (!host || host == MAP_FAILED || mapped < r->size ||
        hv3_aperture_map(g, r->id, req.offset, host, r->size)) {
        g->api.resource_unmap(r->id);
        return H3_ERR;
    }
    r->mapping = host;
    r->offset = req.offset;
    memcpy(out, result, sizeof result);
    *len = sizeof result;
    return H3_MAP;
}
