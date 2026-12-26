// SPDX-License-Identifier: GPL-2.0-or-later
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "gpu3d.h"
#include "gpu_memory.h"

/* BAR pages are guest pages. A host mapping may have a larger page size.
   Never remap or expose neighbouring host pages to implement a small blob. */
enum { BLOB_BITS = 12, BLOB_BYTES = 1u << BLOB_BITS, BLOB_MASK = BLOB_BYTES - 1 };
_Static_assert(HV_GPU_WINDOW_BYTES == H3_BAR_SIZE, "GPU PCI aperture size");

typedef struct BlobRange {
    uint32_t id;
    uint64_t start, end; /* exact byte span [start, end) within BAR2 */
    uint8_t *data;
    struct BlobRange *next;
} BlobRange;

typedef struct Aperture {
    BlobRange *ranges;
    /* calloc leaves the 2 MiB directory sparse until mappings are added. */
    BlobRange *page[H3_BAR_SIZE >> BLOB_BITS];
} Aperture;

/* The rwlock outlives the optional device so a BAR read racing teardown
   cannot take a lock in freed memory. Writers only change metadata. No
   calls to the renderer, device callbacks, or fence waits occur here. */
static pthread_rwlock_t lifetime = PTHREAD_RWLOCK_INITIALIZER;

int hv3_aperture_init(Hv3 *g) {
    if (!g || !g->v || !g->v->m) return -1;
    HvMachine *m = g->v->m;
    Aperture *a = calloc(1, sizeof *a);
    if (!a) return -1;
    pthread_rwlock_wrlock(&lifetime);
    if (g->aperture || m->gpu_window.aperture) {
        pthread_rwlock_unlock(&lifetime);
        free(a);
        return -1;
    }
    __atomic_store_n(&m->gpu_window.base, 0, __ATOMIC_RELEASE);
    g->aperture = m->gpu_window.aperture = a;
    pthread_rwlock_unlock(&lifetime);
    return 0;
}

void hv3_aperture_close(Hv3 *g) {
    if (!g || !g->v || !g->v->m) return;
    HvMachine *m = g->v->m;
    pthread_rwlock_wrlock(&lifetime);
    Aperture *a = g->aperture;
    if (a && a == m->gpu_window.aperture) {
        __atomic_store_n(&m->gpu_window.base, 0, __ATOMIC_RELEASE);
        m->gpu_window.aperture = NULL;
        g->aperture = NULL;
    } else a = NULL;
    pthread_rwlock_unlock(&lifetime);
    if (!a) return;
    while (a->ranges) {
        BlobRange *r = a->ranges;
        a->ranges = r->next;
        free(r);
    }
    free(a);
}

void hv_gpu_bar_update(HvMachine *m, uint64_t base, int enabled) {
    if (!m) return;
    pthread_rwlock_wrlock(&lifetime);
    if (!enabled || !m->gpu_window.aperture || (base & (H3_BAR_SIZE - 1)) ||
        base > UINT64_MAX - H3_BAR_SIZE) base = 0;
    for (int i = 0; base && i < m->nram; i++) {
        const HvRam *ram = &m->ram[i];
        if (ram->size && (base >= ram->pa ? base - ram->pa < ram->size
                                          : ram->pa - base < H3_BAR_SIZE))
            base = 0;
    }
    __atomic_store_n(&m->gpu_window.base, base, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&lifetime);
}

int hv3_aperture_map(Hv3 *g, uint32_t id, uint64_t offset, void *ptr, uint64_t size) {
    if (!g || !ptr || !id || !size || (offset & BLOB_MASK) || ((uintptr_t)ptr & BLOB_MASK) ||
        offset >= H3_BAR_SIZE || size > H3_BAR_SIZE - offset || size > UINTPTR_MAX - (uintptr_t)ptr)
        return -1;
    BlobRange *r = malloc(sizeof *r);
    if (!r) return -1;
    *r = (BlobRange){.id=id, .start=offset, .end=offset+size, .data=ptr};
    size_t first = offset >> BLOB_BITS, last = (r->end - 1) >> BLOB_BITS;
    pthread_rwlock_wrlock(&lifetime);
    Aperture *a = g->aperture;
    if (!a) goto reject;
    for (BlobRange *p = a->ranges; p; p = p->next)
        if (p->id == id) goto reject;
    for (size_t i = first; i <= last; i++)
        if (a->page[i]) goto reject;
    r->next = a->ranges;
    a->ranges = r;
    for (size_t i = first; i <= last; i++) a->page[i] = r;
    pthread_rwlock_unlock(&lifetime);
    return 0;
reject:
    pthread_rwlock_unlock(&lifetime);
    free(r);
    return -1;
}

void hv3_aperture_unmap(Hv3 *g, uint32_t id) {
    if (!g || !id) return;
    BlobRange *r = NULL;
    pthread_rwlock_wrlock(&lifetime);
    Aperture *a = g->aperture;
    if (a) {
        BlobRange **p = &a->ranges;
        while (*p && (*p)->id != id) p = &(*p)->next;
        if ((r = *p)) {
            *p = r->next;
            size_t last = (r->end-1) >> BLOB_BITS;
            for (size_t i = r->start >> BLOB_BITS; i <= last; i++) a->page[i] = NULL;
        }
    }
    pthread_rwlock_unlock(&lifetime);
    free(r);
}

uint8_t *hv_gpu_pin(HvMachine *m, uint64_t pa, size_t len, HvGpuPin *pin) {
    if (!pin) return NULL;
    pin->owner = NULL;
    if (!m || !len || len > BLOB_BYTES - (pa & BLOB_MASK)) return NULL;
    if (pthread_rwlock_rdlock(&lifetime)) return NULL;
    uint64_t base = __atomic_load_n(&m->gpu_window.base, __ATOMIC_RELAXED);
    uint64_t offset = pa - base;
    if (base && offset < H3_BAR_SIZE) {
        Aperture *a = m->gpu_window.aperture;
        BlobRange *r = a->page[offset >> BLOB_BITS];
        if (r && offset + len <= r->end) {
            pin->owner = a;
            return r->data + (offset-r->start);
        }
    }
    pthread_rwlock_unlock(&lifetime);
    return NULL;
}

void hv_gpu_unpin(HvGpuPin *pin) {
    if (pin && pin->owner) {
        pin->owner = NULL;
        pthread_rwlock_unlock(&lifetime);
    }
}

/* Transfer aligned scalars atomically even when the caller's scratch
   buffer is unaligned. This keeps ordinary loads of shared producer and
   consumer indices coherent with the renderer's updates. */
static void copy_span(uint8_t *host, void *buf, size_t len, int write) {
#define SCALAR(T) do { \
    T word; \
    if (write) { \
        memcpy(&word, buf, sizeof word); \
        __atomic_store_n((T *)host, word, __ATOMIC_RELEASE); \
    } else { \
        word = __atomic_load_n((T *)host, __ATOMIC_ACQUIRE); \
        memcpy(buf, &word, sizeof word); \
    } \
    return; \
} while (0)
    if (!((uintptr_t)host & (len-1))) {
        switch (len) {
        case 1: SCALAR(uint8_t);
        case 2: SCALAR(uint16_t);
        case 4: SCALAR(uint32_t);
        case 8: SCALAR(uint64_t);
#if defined(__aarch64__) || defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
        case 16: SCALAR(__uint128_t);
#endif
        }
    }
#undef SCALAR
    if (write) memcpy(host, buf, len);
    else memcpy(buf, host, len);
}

int hv_gpu_xfer(HvMachine *m, uint64_t pa, void *buf, size_t len, int write) {
    if (!hv_gpu_contains(m,pa)) return 0;
    if (!buf || !len) return -1;
    if (len <= BLOB_BYTES - (pa & BLOB_MASK)) {
        HvGpuPin pin;
        uint8_t *host = hv_gpu_pin(m,pa,len,&pin);
        if (!host) return -1;
        copy_span(host,buf,len,write);
        hv_gpu_unpin(&pin);
        return 1;
    }
    if (pthread_rwlock_rdlock(&lifetime)) return -1;
    uint64_t base = __atomic_load_n(&m->gpu_window.base,__ATOMIC_RELAXED);
    uint64_t first = pa - base;
    if (!base || first >= H3_BAR_SIZE || len > H3_BAR_SIZE - first) goto invalid;
    Aperture *a = m->gpu_window.aperture;
    uint64_t end = first + len;
    for (uint64_t off = first; off < end;) {
        BlobRange *r = a->page[off >> BLOB_BITS];
        if (!r || off >= r->end) goto invalid;
        off = r->end;
    }
    for (uint64_t off = first; off < end;) {
        BlobRange *r = a->page[off >> BLOB_BITS];
        size_t part = (r->end < end ? r->end : end) - off;
        copy_span(r->data + (off-r->start), (uint8_t *)buf + (off-first), part, write);
        off += part;
    }
    pthread_rwlock_unlock(&lifetime);
    return 1;
invalid:
    pthread_rwlock_unlock(&lifetime);
    return -1;
}
