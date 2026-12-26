// SPDX-License-Identifier: GPL-2.0-or-later
/* Build a complete RAM-only transfer plan before submitting any file I/O.
   PRP words are consumed once. The controller uses the resulting host spans,
   never the guest list, during transfer and completion. */
#include <sys/uio.h>

enum {
    NVME_PLAN_SPANS = NVME_MAX_XFER / 4096 + 1, /* unaligned PRP1 */
    NVME_PLAN_BUCKETS = 2048,
};

typedef struct HvNvmePlan {
    struct iovec iov[NVME_PLAN_SPANS];
    uint64_t pa[NVME_PLAN_SPANS];
    int count;
    /* Scratch storage in the controller's reusable allocation. Clear only
       the presence bitmap, not the entire hash table, between commands. */
    uint64_t occupied[NVME_PLAN_BUCKETS / 64];
    uint64_t seen[NVME_PLAN_BUCKETS];
} HvNvmePlan;

/* The first data segment may be partial. All remaining data and list
   segments start on distinct controller pages. Treat even a partial-page
   alias as ineligible so the legacy ordered path handles it. */
static int nvme_plan_mark(HvNvmePlan *plan, uint64_t page) {
    unsigned slot = (unsigned)((page * 0x9e3779b97f4a7c15ull) >> 53);
    for (unsigned i = 0; i < NVME_PLAN_BUCKETS; ++i) {
        uint64_t bit = 1ull << (slot & 63);
        uint64_t *word = &plan->occupied[slot >> 6];
        if (!(*word & bit)) {
            *word |= bit;
            plan->seen[slot] = page;
            return 1;
        }
        if (plan->seen[slot] == page) return 0;
        slot = (slot + 1) & (NVME_PLAN_BUCKETS - 1);
    }
    return 0;
}

/* Speculative list parsing cannot invoke MMIO, including for bad pointers. */
static uint8_t *nvme_plan_ram(HvMachine *m, uint64_t pa, uint32_t len, uint32_t ps) {
    HvRam *ram = m->main_ram;
    if (!len || pa > UINT64_MAX - len || pa < ram->pa || len > ram->size ||
        pa - ram->pa > ram->size - len) return NULL;
    if (m->watch_pa && ((pa ^ m->watch_pa) < ps)) return NULL;
    /* Refuse even a partial secondary mapping inside a larger transfer.
       The Windows board normally has a single RAM region. */
    if (m->nram > 1) {
        for (int i = 0; i < m->nram; ++i) {
            HvRam *other = &m->ram[i];
            if (other == ram || !other->size) continue;
            if (pa >= other->pa ? pa - other->pa < other->size : other->pa - pa < len)
                return NULL;
        }
    }
    return ram->host + (pa - ram->pa);
}

static int nvme_plan_append(HvNvmePlan *plan, HvMachine *m, uint64_t pa,
                            uint32_t len, uint32_t ps) {
    uint8_t *host = nvme_plan_ram(m, pa, len, ps);
    if (!host) return 0;
    int i = plan->count;
    if (i && plan->pa[i-1] + plan->iov[i-1].iov_len == pa) {
        plan->iov[i-1].iov_len += len;
    } else {
        if (i >= NVME_PLAN_SPANS) return 0;
        plan->pa[i] = pa;
        plan->iov[i] = (struct iovec){ .iov_base = host, .iov_len = len };
        ++plan->count;
    }
    return 1;
}

static int nvme_plan(HvNvme *nv, uint64_t p1, uint64_t p2,
                     uint32_t bytes, HvNvmePlan *plan) {
    plan->count = 0;
    HvMachine *m = nv->m;
    if (!bytes || bytes > NVME_MAX_XFER || !m->main_ram || !m->main_ram->host ||
        m->main_ram->readonly || m->watch_va) return 0;
    uint32_t ps = page_size_of(nv);
    uint64_t mask = ps - 1;
    uint32_t first = ps - (uint32_t)(p1 & mask);
    if (first > bytes) first = bytes;
    if (!nvme_plan_append(plan, m, p1, first, ps)) return 0;
    bytes -= first;
    if (!bytes) return 1;
    if (bytes <= ps) {
        if ((p2 & mask) || (p1 & ~mask) == p2 ||
            !nvme_plan_append(plan, m, p2, bytes, ps)) goto reject;
        return 1;
    }

    if (p2 & 7) goto reject;
    memset(plan->occupied, 0, sizeof plan->occupied);
    unsigned shift = __builtin_ctz(ps);
    nvme_plan_mark(plan, p1 >> shift);
    while (bytes) {
        if (!nvme_plan_mark(plan, p2 >> shift)) goto reject;
        uint32_t slots = (ps - (uint32_t)(p2 & mask)) / 8;
        uint32_t pages = (bytes + ps - 1) >> shift;
        uint32_t words = pages < slots ? pages : slots;
        const uint8_t *list = nvme_plan_ram(m, p2, words * 8, ps);
        if (!list) goto reject;
        for (uint32_t j = 0; j < words; ++j) {
            uint64_t pa;
            memcpy(&pa, list + 8 * j, sizeof pa);
            if (pa & mask) goto reject;
            if (j + 1 == slots && pages > slots) {
                p2 = pa; /* last entry links to the next list */
                break;
            }
            uint32_t n = bytes < ps ? bytes : ps;
            if (!nvme_plan_mark(plan, pa >> shift) ||
                !nvme_plan_append(plan, m, pa, n, ps)) goto reject;
            bytes -= n;
        }
    }
    return 1;
reject:
    plan->count = 0;
    return 0;
}
