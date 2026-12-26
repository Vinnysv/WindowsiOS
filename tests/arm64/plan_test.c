// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise the production PRP planner without a disk or running VM. The
   oracle knows the original sequence of pages before it is encoded as PRPs. */
#include "nvme.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NVME_MAX_XFER (2u << 20)
static uint32_t page_size_of(const HvNvme *n) {
    unsigned mps = (n->cc >> 7) & 15;
    return 4096u << (mps < 4 ? mps : 4);
}
#include "nvme_plan.inc"

#define BASE (UINT64_C(1) << 34)
#define DATA (BASE + 0x20000)
#define ROM  (BASE - 0x10000)
#define MMIO (BASE - 0x20000)
static HvMachine machine;
static HvNvme nv = {.m = &machine};
static HvNvmePlan plan;
static uint8_t ram[4 << 20], rom[65536];
static unsigned trials, rejects, chains;
static uint32_t seed = 0x5ab147;

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "PRP trial %u, seed %08x, line %d: %s\n", trials, seed, __LINE__, #cond); \
    exit(1); } } while (0)

static uint32_t random32(void) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static uint64_t unexpected_mmio(void *opaque, uint64_t off, unsigned size) {
    (void)opaque; (void)off; (void)size;
    fputs("Planner invoked a device callback\n", stderr);
    exit(1);
}

static void reject(uint64_t first, uint64_t second, uint32_t bytes) {
    CHECK(!nvme_plan(&nv, first, second, bytes, &plan));
    CHECK(plan.count == 0);
    ++rejects;
}

static void store_word(uint64_t addr, uint64_t value) {
    CHECK(addr >= BASE && addr - BASE <= DATA - BASE - 8);
    memcpy(ram + (addr - BASE), &value, 8);
}

static void trial(unsigned offset, unsigned size, unsigned slots, int shuffled) {
    uint32_t ps = page_size_of(&nv);
    uint64_t page[1 + NVME_MAX_XFER / 4096];
    unsigned n = (size + offset + ps - 1) / ps;
    CHECK(n && n <= sizeof page / sizeof page[0]);
    ++trials;
    for (unsigned i = 0; i < n; ++i) {
        page[i] = DATA + i * ps;
        unsigned k = shuffled ? random32() % (i + 1) : i;
        uint64_t tmp = page[k];
        page[k] = page[i];
        page[i] = tmp;
    }
    uint64_t first = page[0] + offset;
    uint64_t second = n == 1 ? MMIO : n == 2 ? page[1] : BASE + ps - 8 * slots;
    uint64_t final_word = 0;
    if (n > 2) {
        uint64_t cursor = second;
        for (unsigned i = 1; i < n; ++i) {
            if (cursor == BASE + ps - 8 && i + 1 < n) {
                store_word(cursor, BASE + ps);
                cursor = BASE + ps;
                ++chains;
            }
            final_word = cursor;
            store_word(cursor, page[i]);
            cursor += 8;
        }
    }
    CHECK(nvme_plan(&nv, first, second, size, &plan));
    /* A subsequent write to the guest list cannot alter the submitted spans. */
    if (final_word) store_word(final_word, MMIO);
    unsigned remain = size, i = 0;
    int spans = 0;
    while (i < n) {
        uint64_t pa = page[i] + (i ? 0 : offset);
        do { ++i; } while (i < n && page[i] == page[i-1] + ps);
        unsigned length = (unsigned)(page[i-1] + ps - pa);
        if (length > remain) length = remain;
        CHECK(spans < plan.count && plan.pa[spans] == pa);
        CHECK(plan.iov[spans].iov_base == ram + (pa - BASE));
        CHECK(plan.iov[spans].iov_len == length);
        remain -= length;
        ++spans;
    }
    CHECK(!remain && plan.count == spans);
    if (n > 2) {
        reject(first, second, size);
        store_word(final_word, page[random32() % (n - 1)]);
        reject(first, second, size);
        store_word(final_word, page[n-1] + 1);
        reject(first, second, size);
        store_word(final_word, BASE);
        reject(first, second, size);
    }
}

int main(void) {
    machine.ram[0] = (HvRam){.pa=ROM, .host=rom, .size=sizeof rom, .readonly=1};
    machine.ram[1] = (HvRam){.pa=BASE, .host=ram, .size=sizeof ram};
    machine.nram = 2;
    machine.main_ram = &machine.ram[1];
    machine.mmio[0] = (HvMmio){.pa=MMIO, .size=65536, .read=unexpected_mmio, .self_locked=1};
    machine.nmmio = 1;

    for (unsigned mps = 0; mps <= 4; ++mps) {
        nv.cc = mps << 7;
        uint32_t ps = page_size_of(&nv);
        uint64_t chain = BASE + ps - 8;
        trial(ps - 1, 1, 1, 0);
        trial(ps - 1, ps + 1, 1, 0);
        trial(ps - 1, ps + 2, 1, 0);
        trial(7, NVME_MAX_XFER, ps/8, 0);
        trial(7, NVME_MAX_XFER, 1, 1);
        for (unsigned i = 0; i < 240; ++i) {
            unsigned offset = random32() % ps;
            unsigned bytes = random32() % NVME_MAX_XFER + 1;
            trial(offset, bytes, 1 + random32() % (ps/8), i % 3 != 0);
        }

        reject(DATA, 0, 0);
        reject(DATA, BASE, NVME_MAX_XFER + 1);
        reject(DATA + 7, DATA, ps);
        reject(DATA, DATA + ps + 1, 2 * ps);
        reject(DATA, BASE + 1, 3 * ps);
        reject(DATA, MMIO, 3 * ps);
        reject(DATA, ROM, 2 * ps);
        reject(ROM, 0, 512);
        reject(UINT64_MAX - 3, 0, 4);
        reject(BASE + sizeof ram, 0, 1);
        store_word(chain, BASE); /* cycling chain */
        reject(DATA, chain, 3 * ps);
        store_word(chain, DATA); /* list aliases first page */
        reject(DATA, chain, 3 * ps);
        store_word(chain, MMIO);
        reject(DATA, chain, 3 * ps);
        store_word(chain, BASE + ps);
        store_word(BASE + ps, BASE + ps); /* list aliases destination */
        store_word(BASE + ps + 8, DATA + 2 * ps);
        reject(DATA, chain, 3 * ps);
        store_word(BASE + ps, DATA + ps);
        machine.watch_pa = BASE + ps + 4;
        reject(DATA, chain, 3 * ps);
        machine.watch_pa = DATA + ps + 8;
        reject(DATA, chain, 3 * ps);
        machine.watch_pa = 0;
        CHECK(nvme_plan(&nv, DATA, chain, 3 * ps, &plan) && plan.count == 1);
    }
    machine.watch_va = 1;
    reject(DATA, 0, 1);
    machine.watch_va = 0;
    machine.main_ram->readonly = 1;
    reject(DATA, 0, 1);
    machine.main_ram->readonly = 0;
    machine.ram[0].pa = DATA + 4096;
    reject(DATA, 0, 8192); /* a controller page spans a smaller ROM mapping */
    machine.main_ram = NULL;
    reject(DATA, 0, 1);
    CHECK(chains >= 10);
    printf("PRP planner: %u valid layouts, %u chained, %u rejected, 0 failures\n",
           trials, chains, rejects);
    return 0;
}
