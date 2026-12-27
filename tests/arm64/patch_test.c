// SPDX-License-Identifier: GPL-2.0-or-later
// Code that keeps changing next to code and data that do not: which writes
// cost translations, and that no CPU ever runs an old one.
#include "dispatch.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PAGE = 1 << HV_TLB_PAGE_BITS, PAGES = 8, CODE = 4, BASE = 0x10000000, STEPS = 40,
       SLOT = 8,                         // words: two to a line
       SLOTS = PAGE / 4 / SLOT / 2,      // the first half of each code page
       DATA = PAGE / 4 / 2,              // its second half
       COPY = 5 * PAGE / 4, STOP = 7 * PAGE / 4 };
#ifdef HV_TEST_QEMU
enum { CPUS = 1, ROUNDS = 600 };  // one mapping for all code: see compile_test.c
#else
enum { CPUS = 6, ROUNDS = 4000 };
#endif
static HvMachine m;
static HvCpu cpus[CPUS];
static _Alignas(16384) uint32_t ram[PAGES * PAGE / 4];
static unsigned imm[CODE * SLOTS], next[CODE * SLOTS];

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "patch_test:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint64_t va(unsigned word) { return BASE + 4ull * word; }
static unsigned at(unsigned slot) { return slot / SLOTS * (PAGE / 4) + slot % SLOTS * SLOT; }
static uint32_t jump(unsigned from, unsigned to) { return 0x14000000u | ((to - from) & 0x3ffffffu); }
static uint64_t perf(unsigned what) {
    uint64_t n = m.perf[what];
    for (int i = 0; i < CPUS; i++) n += m.percpu[i].perf[what];
    return n;
}
static uint64_t rnd(uint64_t *s) {
    *s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17;
    return *s >> 11;
}
static void word(unsigned w, uint32_t value) { CHECK(!hv_phys_write(&m, va(w), &value, 4)); }

// add x0,x0,#imm; eor x0,x0,x0,lsr #9; subs x1,x1,#1; b.eq STOP; b next
static void emit(unsigned slot) {
    unsigned w = at(slot);
    word(w, 0x91000000u | imm[slot] << 10);
    word(w + 1, 0xca402400u);
    word(w + 2, 0xf1000421u);
    word(w + 3, 0x54000000u | ((STOP - (w + 3)) & 0x7ffff) << 5);
    word(w + 4, jump(w + 4, at(next[slot])));
}

static uint64_t model(unsigned slot, unsigned steps, uint64_t x) {
    while (steps--) {
        x += imm[slot];
        x ^= x >> 9;
        slot = next[slot];
    }
    return x;
}

static void run(HvCpu *c, unsigned slot, unsigned steps) {
    c->pc = va(at(slot));
    c->x[0] = slot;
    c->x[1] = steps;
    int rc = hv_run(c);
    uint64_t want = model(slot, steps, slot);
    if (rc == HV_EXIT_HALT && c->pc == va(STOP) && c->x[0] == want) return;
    fprintf(stderr, "patch_test: cpu %u slot %u steps %u: status %d pc %" PRIx64 " x0 %" PRIx64 " expected %" PRIx64 "\n",
            c->index, slot, steps, rc, (uint64_t)c->pc, (uint64_t)c->x[0], want);
    exit(1);
}

static HvBlock *block(unsigned slot) {
    uint64_t a = va(at(slot));
    return hv_block_find(&m, hv_block_hash(a, a, 0), a, a, 0, m.ram[0].page_gen[at(slot) * 4 / PAGE]);
}

static void patch(uint64_t *s) {
    unsigned slot = rnd(s) % (CODE * SLOTS);
    if (rnd(s) & 1) imm[slot] = rnd(s) & 4095;
    else next[slot] = rnd(s) % (CODE * SLOTS);
    emit(slot);
}

static pthread_barrier_t go, done;
static int over, quiet;

static void *worker(void *arg) {
    HvCpu *c = arg;
    uint64_t s = 77 + c->index;
    for (;;) {
        pthread_barrier_wait(&go);
        if (__atomic_load_n(&over, __ATOMIC_ACQUIRE)) return NULL;
        for (int i = 0; i < 4; i++) run(c, rnd(&s) % (CODE * SLOTS), 1 + rnd(&s) % STEPS);
        __atomic_fetch_add(&quiet, 1, __ATOMIC_ACQ_REL);
        pthread_barrier_wait(&done);
    }
}

int main(void) {
    alarm(35);
    CHECK(!hv_machine_init(&m, 32u << 20) && !hv_machine_add_ram(&m, BASE, sizeof ram, ram, 0));
    CHECK(hv_code_line_mask(0, 1) == 1 && hv_code_line_mask(63, 2) == 3 && hv_code_line_mask(0, 4096) == ~0ull);
    CHECK(hv_code_line_mask(4095, 1) == 1ull << 63 && hv_code_line_mask(4032, 512) == 1ull << 63);
    m.stop_pc = va(STOP);
    for (int i = 0; i < CPUS; i++) {
        hv_cpu_reset_index(&cpus[i], &m, i);
        cpus[i].el = cpus[i].spsel = 0;
        cpus[i].cpacr_el1 = 3u << 20;
    }
    uint64_t s = 0x1234567;
    for (unsigned i = 0; i < CODE * SLOTS; i++) imm[i] = i + 1, next[i] = i;
    // 0 -> 2 -> 4 -> 0 in one page, and 6 -> the next page's first -> 6.
    next[0] = 2, next[2] = 4, next[4] = 0, next[6] = SLOTS, next[SLOTS] = 6;
    for (unsigned i = 0; i < CODE * SLOTS; i++) emit(i);
    // One more block that does ordinary stores, which find the code through the TLB:
    // str w2, [x3]; b STOP. And an atomic: ldadd w2, w4, [x3]; b STOP.
    word(COPY, 0xb9000062u), word(COPY + 1, jump(COPY + 1, STOP));
    word(COPY + 8, 0xb8220064u), word(COPY + 9, jump(COPY + 9, STOP));
    HvCpu *c = cpus;
    HvRam *r = m.ram;
    for (int i = 0; i < 3; i++) run(c, 0, STEPS), run(c, 6, STEPS);
    CHECK(block(0) && block(2) && block(4) && block(6) && block(SLOTS) && m.nxchained >= 2);
    const uint32_t *kept = block(0)->code;

    // Data beside the code: nothing is lost, up to a point.
    uint32_t gen = r->page_gen[0];
    uint64_t made = perf(HV_PERF_CODE_MADE), spared = perf(HV_PERF_CODE_SPARED), revived = perf(HV_PERF_CODE_REVIVED);
    for (unsigned i = 0; i < 100; i++) word(DATA + i, i);
    CHECK(r->page_gen[0] == gen && r->code_pages[0] && block(0) && perf(HV_PERF_CODE_SPARED) == spared + 100);
    c->pc = va(COPY), c->x[2] = 99, c->x[3] = va(DATA + 5);
    CHECK(hv_run(c) == HV_EXIT_HALT && ram[DATA + 5] == 99 && r->page_gen[0] == gen);
    c->pc = va(COPY + 8), c->x[2] = 2;
    CHECK(hv_run(c) == HV_EXIT_HALT && ram[DATA + 5] == 101 && c->x[4] == 99 && r->page_gen[0] == gen);
    for (unsigned i = 0; i < 300 && r->code_pages[0]; i++) word(DATA + i, i);
    CHECK(!r->code_pages[0] && r->page_gen[0] == gen + 1 && !block(0));
    made = perf(HV_PERF_CODE_MADE);
    run(c, 0, STEPS);
    // Its blocks come back as they were, and are chained up again.
    CHECK(perf(HV_PERF_CODE_MADE) == made && perf(HV_PERF_CODE_REVIVED) >= revived + 3 && block(0)->code == kept);

    // Change the middle one of three chained blocks: only it is made again.
    // The first still led to the old one when it was dropped.
    for (int i = 0; i < 3; i++) run(c, 0, STEPS);
    made = perf(HV_PERF_CODE_MADE);
    imm[2] = 1000, emit(2);
    CHECK(!block(0) && !block(2));
    for (int i = 0; i < 3; i++) run(c, 0, STEPS);
    CHECK(perf(HV_PERF_CODE_MADE) == made + 1 && block(0)->code == kept);
    // The same by a store and by an atomic from guest code.
    imm[2] = 1001;
    c->pc = va(COPY), c->x[2] = 0x91000000u | imm[2] << 10, c->x[3] = va(at(2));
    CHECK(hv_run(c) == HV_EXIT_HALT && !block(2));
    run(c, 0, STEPS);
    imm[2] = 1003;
    c->pc = va(COPY + 8), c->x[2] = 2u << 10;
    CHECK(hv_run(c) == HV_EXIT_HALT && !block(2));
    run(c, 0, STEPS);
    // A change in one page undoes what other pages chained into it, only that.
    for (int i = 0; i < 3; i++) run(c, 6, STEPS);
    uint32_t links = m.nxchained;
    made = perf(HV_PERF_CODE_MADE);
    imm[SLOTS] = 77, emit(SLOTS);
    CHECK(block(6) && !block(SLOTS) && m.nxchained < links);
    for (int i = 0; i < 3; i++) run(c, 6, STEPS);
    CHECK(perf(HV_PERF_CODE_MADE) == made + 1 && m.nxchained == links);

    // At random, on every CPU at once, with writes that change nothing (to
    // code) and writes of data landing in the same pages meanwhile.
    pthread_t threads[CPUS];
    CHECK(!pthread_barrier_init(&go, NULL, CPUS + 1) && !pthread_barrier_init(&done, NULL, CPUS + 1));
    for (int i = 0; i < CPUS; i++) CHECK(!pthread_create(&threads[i], NULL, worker, &cpus[i]));
    for (int round = 0; round < ROUNDS; round++) {
        for (unsigned k = rnd(&s) % 6; k; k--) patch(&s);
        __atomic_store_n(&quiet, 0, __ATOMIC_RELEASE);
        pthread_barrier_wait(&go);
        while (__atomic_load_n(&quiet, __ATOMIC_ACQUIRE) < CPUS) {
            unsigned page = rnd(&s) % CODE * (PAGE / 4);
            if (rnd(&s) & 3) word(page + DATA + rnd(&s) % DATA, (uint32_t)s);
            else {
                unsigned w = at(rnd(&s) % (CODE * SLOTS));
                word(w, ram[w]);
            }
            for (volatile int spin = 0; spin < 400; spin++) {}
        }
        pthread_barrier_wait(&done);
    }
    __atomic_store_n(&over, 1, __ATOMIC_RELEASE);
    pthread_barrier_wait(&go);
    for (int i = 0; i < CPUS; i++) pthread_join(threads[i], NULL);
    CHECK(!m.stats.block_flushes || perf(HV_PERF_CODE_MADE));
    printf("patch: %d rounds on %d CPUs correct; %" PRIu64 " made, %" PRIu64 " kept, %" PRIu64 " drops, %" PRIu64 " writes spared\n",
           ROUNDS, CPUS, perf(HV_PERF_CODE_MADE), perf(HV_PERF_CODE_REVIVED), perf(HV_PERF_CODE_DROPS), perf(HV_PERF_CODE_SPARED));
    hv_machine_free(&m);
    return 0;
}
