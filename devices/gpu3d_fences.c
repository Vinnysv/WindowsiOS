// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { FENCE = 1, RING_IDX = 2, RINGS = 64 };

/* Each successful deferred response is exactly one header. Snapshot only the
   bytes needed for that response, including arbitrarily split descriptors.
   The queue's owner serializes queue access. Callback threads can only mark
   tickets ready, never write guest memory or touch the interrupt controller. */
typedef struct Pending {
    struct Pending *next;
    uint64_t token;
    uint64_t desc, avail, used;
    uint16_t size, head, nseg;
    uint8_t ready, async;
    Hv3Header reply;
    HvVirtqSeg seg[sizeof(Hv3Header)];
} Pending;

typedef struct Fences {
    pthread_mutex_t lock;
    Pending *first, *last;
    uint64_t context_serial;
    uint32_t global_serial;
    Pending pending[HV_VIRTQ_MAX_SIZE];
} Fences;

int hv3_fences_init(Hv3 *g) {
    if (!g || g->fences) return -1;
    Fences *f = calloc(1, sizeof *f);
    if (!f) return -1;
    if (pthread_mutex_init(&f->lock, NULL)) {
        free(f);
        return -1;
    }
    g->fences = f;
    return 0;
}

/* Only the queue owner modifies the list: the GPU thread, or without one
   whoever holds dev_mu. */
int hv3_fences_pending(Hv3 *g) {
    Fences *f = g ? g->fences : NULL;
    return f && f->first;
}

/* The queue owner alone modifies links. Native D3D and Vulkan rings can
   complete independently of EGL. Context zero and GL keep normal polling. */
int hv3_async_only(Hv3 *g) {
    Fences *f = g ? g->fences : NULL;
    if (!f || !f->first || !g->notify_ready) return 0;
    for (Pending *p = f->first; p; p = p->next)
        if (!p->async) return 0;
    return 1;
}

void hv3_fences_reset(Hv3 *g) {
    Fences *f = g ? g->fences : NULL;
    if (!f) return;
    pthread_mutex_lock(&f->lock);
    for (Pending *p = f->first; p; p = p->next) p->token = 0;
    f->first = f->last = NULL;
    /* The old queue is gone. Do not return heads to its replacement, and
       keep the serials so late callbacks cannot match recycled descriptors. */
    pthread_mutex_unlock(&f->lock);
}

/* Renderer cleanup must have quiesced callbacks before this call. */
void hv3_fences_close(Hv3 *g) {
    Fences *f = g ? g->fences : NULL;
    if (!f) return;
    g->fences = NULL;
    pthread_mutex_destroy(&f->lock);
    free(f);
}

void hv3_fence(void *cookie, uint32_t token) {
    Hv3 *g = cookie;
    Fences *f = g ? g->fences : NULL;
    if (!f || !token) return;
    pthread_mutex_lock(&f->lock);
    /* virgl_renderer_create_fence uses a mergeable context-zero timeline.
       Find the exact internal token before retiring its predecessors. A
       stale or repeated notification must never release newer submissions. */
    Pending *end = f->first;
    while (end && ((end->reply.flags & RING_IDX) || end->token != token))
        end = end->next;
    if (end) {
        for (Pending *p = f->first; p != end->next; p = p->next)
            if (!(p->reply.flags & RING_IDX)) p->ready = 1;
    }
    pthread_mutex_unlock(&f->lock);
}

void hv3_context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t token) {
    Hv3 *g = cookie;
    Fences *f = g ? g->fences : NULL;
    if (!f || !token) return;
    int wake = 0;
    pthread_mutex_lock(&f->lock);
    for (Pending *p = f->first; p; p = p->next) {
        if ((p->reply.flags & RING_IDX) && p->token == token &&
            p->reply.ctx == ctx && p->reply.ring == ring) {
            wake = p->async && !p->ready;
            p->ready = 1;
            break;
        }
    }
    pthread_mutex_unlock(&f->lock);
    if (!wake) return;
    if (g->notify_owner) g->notify_owner(g->v);
    else g->notify_ready(g->v->m);
}

void hv3_cancel_context(Hv3 *g, uint32_t ctx) {
    Fences *f = g ? g->fences : NULL;
    if (!f) return;
    /* Destroy can follow a submit in the same notify, before a periodic
       poll has seen its completion. Preserve work already retired by the
       renderer and cancel only tickets that would otherwise be orphaned. */
    if (f->first && g->api.poll) g->api.poll();
    pthread_mutex_lock(&f->lock);
    for (Pending *p = f->first; p; p = p->next) {
        if ((p->reply.flags & RING_IDX) && p->reply.ctx == ctx && !p->ready) {
            p->reply.op = H3_CTX;
            p->ready = 1;
        }
    }
    pthread_mutex_unlock(&f->lock);
}

static void remove_pending(Fences *f, Pending *prev, Pending *p) {
    if (prev) prev->next = p->next;
    else f->first = p->next;
    if (f->last == p) f->last = prev;
    p->token = 0;
}

int hv3_defer(Hv3 *g, const HvVirtqElem *elem, const Hv3Header *reply) {
    if (!reply || !(reply->flags & FENCE) || reply->op != H3_OK) return 0;
    Fences *f = g ? g->fences : NULL;
    if (!f || !g->v || !elem || !g->api.poll ||
        elem->nseg < 1 || elem->nseg > HV_VIRTQ_MAX_SEGS) return -1;
    HvVirtq *q = &g->v->q[0];
    if (!q->enabled || elem->head >= q->size || q->size > HV_VIRTQ_MAX_SIZE ||
        !q->out[elem->head]) return -1;
    Pending *p = &f->pending[elem->head];
    if (p->token) return -1;
    const int per_ring = reply->flags & RING_IDX;
    p->async = 0;
    if (per_ring) {
        Hv3Context *context = hv3_context(g,reply->ctx);
        if (!g->api.context_create_fence || !reply->ctx ||
            reply->ring >= RINGS || !context) return -1;
        p->async = g->notify_ready && (context->cap == 7 || context->cap == 4);
    } else if (!g->api.create_fence) return -1;

    p->reply = *reply;
    if (!per_ring) p->reply.ring = 0;
    p->size = q->size;
    p->used = q->used;
    p->desc = q->desc;
    p->avail = q->avail;
    p->head = elem->head;
    p->ready = p->nseg = 0;
    p->next = NULL;
    uint32_t remaining = sizeof *reply;
    for (int i = 0; remaining && i < elem->nseg; ++i) {
        HvVirtqSeg seg = elem->seg[i];
        if (!seg.write || !seg.len) continue;
        if (seg.len > remaining) seg.len = remaining;
        if (seg.addr > UINT64_MAX - seg.len) return -1;
        p->seg[p->nseg++] = seg;
        remaining -= seg.len;
    }
    if (remaining) return -1;

    /* Keep the guest's arbitrary 64-bit ID in the response. The renderer
       sees a unique cookie even if the driver reuses the same ID. */
    if (per_ring) {
        if (!++f->context_serial) ++f->context_serial;
        p->token = f->context_serial;
    } else {
        if (!++f->global_serial) ++f->global_serial;
        p->token = f->global_serial;
    }
    pthread_mutex_lock(&f->lock);
    Pending *prev = f->last;
    if (prev) prev->next = p;
    else f->first = p;
    f->last = p;
    pthread_mutex_unlock(&f->lock);

    /* A renderer may invoke a callback synchronously. Never hold the list
       lock across a renderer call. The non-ring path is valid even for a
       fenced CTX_DESTROY, where the guest context no longer exists. */
    int rc = per_ring
        ? g->api.context_create_fence(reply->ctx, 0, reply->ring, p->token)
        : g->api.create_fence((int)(uint32_t)p->token, 0);
    if (!rc) return 1;
    pthread_mutex_lock(&f->lock);
    remove_pending(f, prev, p);
    pthread_mutex_unlock(&f->lock);
    return -1;
}

unsigned hv3_retire(Hv3 *g) {
    if (!hv3_fences_pending(g)) return 0;
    Fences *f = g->fences;
    HvVirtio *v = g->v;
    HvVirtq *q = &v->q[0];
    if (!hv3_async_only(g)) g->api.poll();
    unsigned completed = 0;
    pthread_mutex_lock(&f->lock);
    Pending *prev = NULL, *p = f->first;
    while (p) {
        if (!p->ready) {
            prev = p;
            p = p->next;
            continue;
        }
        remove_pending(f, prev, p);
        pthread_mutex_unlock(&f->lock);
        if (q->enabled && q->size == p->size && q->desc == p->desc &&
            q->avail == p->avail && q->used == p->used && q->out[p->head]) {
            HvVirtqElem elem;
            elem.head = p->head;
            elem.nseg = p->nseg;
            memcpy(elem.seg, p->seg, p->nseg * sizeof(*p->seg));
            uint32_t n = hv_virtq_write(v, &elem, 0, &p->reply, sizeof(p->reply));
            hv_virtq_push(v, 0, &elem, n);
            completed++;
        }
        pthread_mutex_lock(&f->lock);
        p = prev ? prev->next : f->first;
    }
    pthread_mutex_unlock(&f->lock);
    return completed;
}

void hv3_poll(Hv3 *g) {
    if (hv3_retire(g)) hv_virtio_queue_interrupt(g->v, 0);
}
