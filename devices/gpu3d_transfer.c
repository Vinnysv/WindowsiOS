// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* virglrenderer.h intentionally leaves this type opaque. Its public ABI
   matches the six 32-bit words of virtio_gpu_box (virgl_hw.h). */
struct virgl_box {
    uint32_t x, y, z, w, h, d;
};

typedef struct {
    uint64_t addr;
    uint32_t bytes, padding;
} Hv3Entry;

_Static_assert(sizeof(struct virgl_box) == 24, "virgl transfer box");
_Static_assert(sizeof(Hv3Entry) == 16, "virtio GPU memory entry");

/* The caller checks the complete packet length. Never retain pointers into
   that packet. virgl borrows this array through detach or destruction. */
int hv3_backing(Hv3 *g, Hv3Resource *r, const uint8_t *entries, uint32_t count) {
    if (!g || !g->v || !g->v->m || !r || r->iov || r->niov || !entries ||
        !count || count > H3_MAX_CMD / sizeof(Hv3Entry) || g->backing_bytes > H3_BAR_SIZE)
        return -1;
    HvMachine *m = g->v->m;
    HvRam *ram = m->main_ram;
    if (!ram || !ram->host || ram->readonly) return -1;

    /* Bound descriptor storage independently of the byte budget, even
       when many one-byte ranges are presented. */
    uint64_t descriptors = count;
    for (unsigned i = 0; i < H3_MAX_RES; ++i) descriptors += g->resources[i].niov;
    if (descriptors > H3_MAX_CMD / sizeof(Hv3Entry)) return -1;

    struct iovec *iov = calloc(count, sizeof(*iov));
    if (!iov) return -1;
    const uint64_t room = H3_BAR_SIZE - g->backing_bytes;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Hv3Entry entry;
        memcpy(&entry, entries + (size_t)i * sizeof(entry), sizeof(entry));
        uint64_t offset = entry.addr - ram->pa;
        if (!entry.bytes || entry.addr < ram->pa || entry.addr > UINT64_MAX - entry.bytes ||
            offset >= ram->size || entry.bytes > ram->size - offset ||
            entry.bytes > room - total) {
            free(iov);
            return -1;
        }
        for (int j = 0; j < m->nram; ++j) {
            const HvRam *other = &m->ram[j];
            if (other == ram || !other->size) continue;
            if (entry.addr >= other->pa ? entry.addr - other->pa < other->size
                                        : other->pa - entry.addr < entry.bytes) {
                free(iov);
                return -1;
            }
        }
        iov[i].iov_base = ram->host + offset;
        iov[i].iov_len = entry.bytes;
        total += entry.bytes;
    }
    g->backing_bytes += total;
    r->iov = iov;
    r->niov = count;
    return 0;
}

static uint64_t backing_length(const Hv3Resource *r) {
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < r->niov; ++i) bytes += r->iov[i].iov_len;
    return bytes;
}

void hv3_free_backing(Hv3 *g, Hv3Resource *r) {
    if (!r || !r->iov) return;
    g->backing_bytes -= backing_length(r);
    free(r->iov);
    r->iov = NULL;
    r->niov = 0;
}

/* Contiguous and scattered backing have the same logical byte order.
   Notify the CPU only for intersecting physical pages. */
static void notify_written(HvMachine *m, const Hv3Resource *r, uint64_t offset, uint64_t length) {
    const HvRam *ram = m->main_ram;
    for (uint32_t i = 0; i < r->niov && length; ++i) {
        const struct iovec *v = &r->iov[i];
        if (offset >= v->iov_len) {
            offset -= v->iov_len;
            continue;
        }
        uint64_t n = v->iov_len - offset;
        if (n > length) n = length;
        uint64_t pa = ram->pa + ((uint8_t *)v->iov_base - ram->host);
        hv_dma_written(m, pa + offset, n);
        length -= n;
        offset = 0;
    }
}

/* The Windows desktop's linear transfer formats all use four bytes.
   virgl validates other layouts against its own format and mip metadata. */
static int linear32(uint32_t format) {
    switch (format) {
    case 1: case 2: case 3: case 4: case 8: case 67: case 68: case 121: case 134:
        return 1;
    default:
        return 0;
    }
}

H3_CMD(hv3_transfer_cmd) {
    (void)out;
    if (!len) return H3_PARAM;
    *len = 0;
    if (!g || !g->v || !g->v->m || !cmd || size < sizeof(Hv3Header)) return H3_PARAM;
    Hv3Header head;
    memcpy(&head, cmd, sizeof(head));
    uint32_t id, level = 0, stride = 0, layer = 0, ctx = 0;
    uint64_t offset;
    struct virgl_box box;
    const int readback = head.op == 0x0206;
    if (head.op == 0x0105) {
        if (size != 56) return H3_PARAM;
        uint32_t rect[4];
        memcpy(rect, cmd + 24, sizeof(rect));
        box = (struct virgl_box){rect[0], rect[1], 0, rect[2], rect[3], 1};
        memcpy(&offset, cmd + 40, 8);
        memcpy(&id, cmd + 48, 4);
    } else if (head.op == 0x0205 || readback) {
        if (size != 72) return H3_PARAM;
        memcpy(&box, cmd + 24, sizeof(box));
        memcpy(&offset, cmd + 48, 8);
        memcpy(&id, cmd + 56, 4);
        memcpy(&level, cmd + 60, 4);
        memcpy(&stride, cmd + 64, 4);
        memcpy(&layer, cmd + 68, 4);
        ctx = head.ctx;
        if (ctx && !hv3_context(g, ctx)) return H3_CTX;
    } else return H3_PARAM;

    Hv3Resource *r = hv3_resource(g, id);
    if (!r || !r->iov || !r->niov) return H3_RES;
    if (level > 31 || !box.w || !box.h || !box.d ||
        (uint64_t)box.x + box.w > INT_MAX || (uint64_t)box.y + box.h > INT_MAX ||
        (uint64_t)box.z + box.d > INT_MAX || stride > INT_MAX || layer > INT_MAX)
        return H3_PARAM;
    uint32_t width = r->width >> level, height = r->height >> level;
    if ((r->width && box.x + box.w > (width ? width : 1)) ||
        (r->height && box.y + box.h > (height ? height : 1))) return H3_PARAM;

    uint64_t bytes = backing_length(r);
    if (offset >= bytes) return H3_PARAM;
    uint64_t length = bytes - offset;
    if (linear32(r->format) && (width || stride)) {
        uint64_t row = (uint64_t)box.w * 4;
        uint64_t pitch = stride ? stride : (uint64_t)width * 4;
        if (pitch < row || row > length ||
            box.h - 1 > (length - row) / pitch) return H3_PARAM;
        uint64_t plane = layer ? layer : pitch * (height ? height : 1);
        uint64_t image = (box.h - 1) * pitch + row;
        if (box.d > 1 && (plane < image || box.d - 1 > (length - image) / plane))
            return H3_PARAM;
        length = (box.d - 1) * plane + image;
    }
    if (!readback && g->api.transfer_write_iov)
        return g->api.transfer_write_iov(id, ctx, (int)level, stride, layer, &box,
                                         offset, r->iov, r->niov) ? H3_ERR : H3_OK;
    if (!readback || !g->api.transfer_read_iov) return H3_ERR;
    int rc = g->api.transfer_read_iov(id, ctx, level, stride, layer, &box,
                                      offset, r->iov, (int)r->niov);
    /* An error can follow a partial write. Invalidate before the control
       queue publishes its completion, including on that error path. */
    notify_written(g->v->m, r, offset, length);
    return rc ? H3_ERR : H3_OK;
}
