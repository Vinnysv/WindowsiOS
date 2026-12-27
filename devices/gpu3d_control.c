// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <stdlib.h>
#include <string.h>

enum { H3_FENCE = 1, H3_RING = 2 };
_Static_assert(sizeof(Hv3Header) == 24, "VirtIO GPU control header");

typedef uint32_t (*Handler)(Hv3 *, const uint8_t *, uint32_t, uint8_t *, uint32_t *);

/* GET_DISPLAY_INFO and GET_EDID stay on the original display path. */
static Handler handler_for(uint32_t op) {
    switch (op) {
    case 0x0101: case 0x0102: case 0x0106: case 0x0107: case 0x0204:
        return hv3_resource_cmd;
    case 0x0103: case 0x0104: case 0x010d:
        return hv3_display_cmd;
    case 0x0105: case 0x0205: case 0x0206:
        return hv3_transfer_cmd;
    case 0x0108: case 0x0109:
        return hv3_caps_cmd;
    case 0x010c: case 0x0208: case 0x0209:
        return hv3_blob_cmd;
    case 0x0200: case 0x0201: case 0x0202: case 0x0203: case 0x0207:
        return hv3_context_cmd;
    default:
        return NULL;
    }
}

/* The queue's owner runs one command at a time. The descriptor chain is already
   popped, but Windows can change its backing while the renderer is running.
   Operate on one aligned copy, including any scatter/gather command tail. */
/* One VM runs at a time, and its requests one after another. The status writer
   only reads, so a count may trail by one. */
static uint32_t error_kind[H3_ERROR_KINDS], error_count[H3_ERROR_KINDS];

static void note_error(uint32_t kind) {
    for (unsigned i = 0; i < H3_ERROR_KINDS; i++) {
        uint32_t seen = __atomic_load_n(&error_kind[i], __ATOMIC_RELAXED);
        if (seen && seen != kind) continue;
        __atomic_fetch_add(&error_count[i], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&error_kind[i], kind, __ATOMIC_RELEASE);
        return;
    }
}

void hv3_error_kinds(uint32_t kind[H3_ERROR_KINDS], uint32_t count[H3_ERROR_KINDS]) {
    for (unsigned i = 0; i < H3_ERROR_KINDS; i++) {
        kind[i] = __atomic_load_n(&error_kind[i], __ATOMIC_ACQUIRE);
        count[i] = __atomic_load_n(&error_count[i], __ATOMIC_RELAXED);
    }
}

void hv3_errors_reset(void) {
    for (unsigned i = 0; i < H3_ERROR_KINDS; i++) {
        __atomic_store_n(&error_kind[i], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&error_count[i], 0, __ATOMIC_RELAXED);
    }
}

int hv3_control(Hv3 *g, const HvVirtqElem *elem) {
    if (!g || !g->v || !elem) return 0;
    __atomic_fetch_add(&g->commands, 1, __ATOMIC_RELAXED);
    uint64_t readable = 0, writable = 0;
    if (elem->nseg < 1 || elem->nseg > HV_VIRTQ_MAX_SEGS) goto malformed;
    for (int i = 0; i < elem->nseg; ++i) {
        const HvVirtqSeg *seg = &elem->seg[i];
        if (!seg->len) continue;
        if (seg->addr > UINT64_MAX - seg->len) goto malformed;
        /* Reject an unwriteable response chain before a resource operation
           can succeed. Queue buffers on the Windows board use main RAM. */
        HvRam *ram = g->v->m ? g->v->m->main_ram : NULL;
        if (ram && (!ram->host || (seg->write && ram->readonly) ||
                    seg->len > ram->size || seg->addr - ram->pa > ram->size - seg->len))
            goto malformed;
        if (seg->write) writable += seg->len;
        else readable += seg->len;
    }
    if (readable < sizeof(Hv3Header) || writable < sizeof(Hv3Header)) goto malformed;

    _Alignas(16) uint8_t small_cmd[512];
    _Alignas(16) uint8_t small_reply[sizeof(Hv3Header) + 64] = {0};
    uint8_t *cmd = small_cmd, *out = small_reply;
    uint32_t size = readable <= H3_MAX_CMD ? (uint32_t)readable : sizeof(Hv3Header);
    Hv3Header request, reply = {.op = H3_PARAM};
    uint32_t len = 0;
    int deferred = 0;
    if (size > sizeof(small_cmd)) {
        cmd = malloc(size);
        if (!cmd) {
            size = sizeof(Hv3Header);
            cmd = small_cmd;
            reply.op = H3_NOMEM;
        }
    }
    if (hv_virtq_read(g->v, elem, 0, cmd, size) != size) {
        if (cmd != small_cmd) free(cmd);
        goto malformed;
    }
    memcpy(&request, cmd, sizeof request);
    reply.flags = request.flags & (H3_FENCE | H3_RING);
    reply.ctx = request.ctx;
    if (reply.flags & H3_FENCE) reply.fence = request.fence;
    if (reply.flags & H3_RING) reply.ring = request.ring & 0xffu;
    if (size != readable || request.flags != reply.flags ||
        ((reply.flags & H3_RING) && (!(reply.flags & H3_FENCE) || !request.ctx || reply.ring >= 64)))
        goto done;
    Handler fn = handler_for(request.op);
    if (!fn) {
        reply.op = H3_ERR;
        goto done;
    }

    /* Only GET_CAPSET has a variable-sized response. Check fixed reply
       space before MAP_BLOB can change the aperture. */
    uint64_t body = writable - sizeof(Hv3Header);
    if ((request.op == 0x0208 && body < 8) || (request.op == 0x0108 && body < 16))
        goto done;
    uint32_t cap = body > H3_MAX_REPLY ? H3_MAX_REPLY : (uint32_t)body;
    if (request.op != 0x0109 && cap > 64) cap = 64;
    if (cap > 64) {
        uint8_t *large = calloc(1, sizeof(Hv3Header) + cap);
        if (!large) {
            reply.op = H3_NOMEM;
            goto done;
        }
        out = large;
    }
    /* Proxy submissions do not use a GL context. Keep EGL for legacy
       global fences, shared resource operations and all VirGL work. */
    int need_egl = 1;
    if (g->notify_ready && request.op == 0x0207 &&
        (!(reply.flags & H3_FENCE) || (reply.flags & H3_RING))) {
        Hv3Context *context = hv3_context(g, request.ctx);
        if (context && (context->cap == 7 || context->cap == 4)) need_egl = 0;
    }
    if (need_egl && hv3_egl_bind(g) != 0) {
        reply.op = H3_ERR;
        goto done;
    }
    len = cap;
    reply.op = fn(g, cmd, size, out + sizeof(Hv3Header), &len);
    if (reply.op == H3_OK) {
        len = 0;
        if (request.op == 0x0207) __atomic_fetch_add(&g->submits, 1, __ATOMIC_RELAXED);
        if (reply.flags & H3_FENCE) {
            deferred = hv3_defer(g, elem, &reply);
            if (deferred < 0) reply.op = H3_ERR;
        }
    } else if (reply.op == H3_INFO || reply.op == H3_MAP || reply.op == H3_CAP) {
        if (!len || len > cap) reply.op = H3_ERR;
    } else if (reply.op < H3_ERR || reply.op > H3_PARAM) {
        reply.op = H3_ERR;
    }
    if (need_egl) hv3_egl_unbind(g);
done:
    if (cmd != small_cmd) free(cmd);
    if (deferred > 0) {
        /* The pending fence now owns the response and the queue head. */
        if (out != small_reply) free(out);
        return -1;
    }
    if (reply.op >= H3_ERR) len = 0;
    memcpy(out, &reply, sizeof reply);
    uint32_t written = hv_virtq_write(g->v, elem, 0, out, sizeof reply + len);
    if (out != small_reply) free(out);
    if (reply.op >= H3_ERR || written != sizeof reply + len) {
        // Diagnostic metadata only. Never export payloads, IDs or pointers.
        g->last_error = ((request.op & 0xffffu) << 16) |
                        (written == sizeof reply + len ? reply.op : 0xfffeu);
        note_error(g->last_error);
        __atomic_fetch_add(&g->errors, 1, __ATOMIC_RELAXED);
    }
    return (int)written;

malformed:
    g->last_error = 0xffffu;
    note_error(g->last_error);
    __atomic_fetch_add(&g->errors, 1, __ATOMIC_RELAXED);
    return 0;
}
