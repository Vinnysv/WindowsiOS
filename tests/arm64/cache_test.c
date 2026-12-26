// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the normal capacity path, including stale chain targets after reuse.
#include "harness.h"
#include <stdlib.h>

static HvMachine m;
static HvCpu cpu;
static uint32_t *ram;

// Word indices into guest RAM. VA == PA, but deliberately not the host address
// so cross-page chains can use a nonzero mapping addend.
enum {
    PAGE = (1 << HV_TLB_PAGE_BITS) / 4, START = 0, DIRECT = 8, DONE = 16,
    STOP = 32, TEST = 40, DEFERRED = 48, FN = PAGE, ALT = 2 * PAGE, PAGES = 2048
};

#define CHECK(expr) do { if (!(expr)) {                                      \
    fprintf(stderr, "cache_test:%d: %s (gen %u, blocks %d)\n",                \
            __LINE__, #expr, m.jit_gen, m.nblocks); exit(1);                   \
} } while (0)

static uint64_t va(unsigned word) { return 0x10000000ull + 4ull * word; }
static uint32_t add(unsigned imm) { return 0x91000000u | imm << 10; } // ADD X0,X0,#imm
static uint32_t jump(unsigned from, unsigned to) {
    return 0x14000000u | ((to - from) & 0x3ffffffu);
}

static HvBlock *lookup(unsigned word) {
    uint64_t a = va(word);
    return hv_block_find(&m, hv_block_hash(a, a, 0), a, a, 0, m.ram[0].page_gen[word / PAGE]);
}

static void run(unsigned word, unsigned x1, unsigned expected) {
    // Reuse this CPU. Resetting it would mask stale JC, IJC and RET entries.
    cpu.pc = va(word);
    cpu.x[0] = 0;
    cpu.x[1] = x1;
    cpu.x[2] = va(DONE);
    int status = hv_run(&cpu);
    if (status != HV_EXIT_HALT || cpu.pc != va(STOP) || cpu.x[0] != expected) {
        fprintf(stderr, "word %u, x1 %u, status %d, pc %llx, x0 %llu expected %u\n",
                word, x1, status, (unsigned long long)cpu.pc,
                (unsigned long long)cpu.x[0], expected);
        exit(1);
    }
}

static void fill(void) {
    static unsigned next = 4;
    CHECK(next < PAGES);
    unsigned i = next++ * PAGE;
    ram[i] = add(next);
    ram[i + 1] = jump(i + 1, STOP);
    run(i, 0, next);
}

static void rotate(void) {
    uint32_t gen = m.jit_gen;
    while (m.jit_gen == gen) fill();
    // Overwrite slots previously occupied by early transient blocks.
    for (unsigned i = 0; i < 8; i++) fill();
}

int main(void) {
    int banks = getenv("HV_CODE_BANKS") && atoi(getenv("HV_CODE_BANKS"));
    CHECK(!hv_machine_init(&m, 16u << 20));
    // Padding lets us exhaust the actual allocator with hundreds of blocks
    // rather than hundreds of thousands, even under qemu-user.
    hv_knob[HV_K_TEST1] = 16384;
    size_t bytes = PAGES * PAGE * sizeof(uint32_t);
    ram = aligned_alloc(16384, bytes);
    CHECK(ram && !hv_machine_add_ram(&m, va(0), bytes, ram, 0));
    memset(ram, 0, bytes);
    hv_cpu_reset(&cpu, &m);
    cpu.el = cpu.spsel = 0;
    cpu.cpacr_el1 = 3u << 20;
    m.stop_pc = va(STOP);
    ram[START] = 0xb4000001u | (ALT - START) << 5; // CBZ X1,ALT
    ram[1] = 0x80000000u | jump(1, FN);            // BL FN
    ram[2] = add(1);
    ram[3] = jump(3, DONE);
    ram[DIRECT] = jump(DIRECT, ALT);
    ram[DONE] = add(4);
    ram[DONE + 1] = jump(DONE + 1, STOP);
    ram[TEST] = 0xb4000001u | (DEFERRED - TEST) << 5;
    ram[TEST + 1] = jump(TEST + 1, DONE);
    ram[DEFERRED] = add(37);
    ram[DEFERRED + 1] = jump(DEFERRED + 1, STOP);
    for (unsigned i = 64; i < 256; i += 2) {
        ram[i] = add(i);
        ram[i + 1] = jump(i + 1, STOP);
    }
    ram[FN] = add(2);
    ram[FN + 1] = 0xd65f03c0u;                      // RET X30
    ram[ALT] = add(5);
    ram[ALT + 1] = 0xd61f0040u;                     // BR X2

    run(START, 1, 7);
    rotate();
    run(START, 1, 7);
    CHECK(lookup(START) && lookup(FN));
    const uint32_t *entry = lookup(START)->code;
    if (banks) CHECK(lookup(START)->bank && lookup(FN)->bank);
    // ALT is first seen in this epoch. Both conditional and unconditional
    // branches from a recurring page now lead to a disposable page.
    for (int i = 0; i < 3; i++) {
        run(START, 0, 9);
        run(DIRECT, 0, 9);
    }
    CHECK(lookup(ALT));
    if (banks) CHECK(!lookup(ALT)->bank && lookup(DIRECT)->bank);
    rotate();
    CHECK(!lookup(ALT));
    if (banks) CHECK(lookup(START) && lookup(START)->code == entry);
    uint64_t before = m.stats.translations;
    run(START, 1, 7);
    uint64_t rebuilt = m.stats.translations - before;
    CHECK(banks ? rebuilt == 0 : rebuilt > 0);
    run(START, 0, 9);
    run(DIRECT, 0, 9);

    // Modify two different destinations through the guest RAM write API.
    // Invalidation must sever incoming chains without retiring the caller.
    uint32_t op = add(11);
    CHECK(!hv_phys_write(&m, va(FN), &op, 4));
    CHECK(!lookup(FN) && lookup(START));
    run(START, 1, 16);
    op = add(19);
    CHECK(!hv_phys_write(&m, va(ALT), &op, 4));
    CHECK(!lookup(ALT));
    run(DIRECT, 0, 23);
    run(START, 0, 23);
    for (int i = 0; i < 2; i++) {
        rotate();
        run(START, 1, 16);
        run(START, 0, 23);
        run(DIRECT, 0, 23);
    }
    // Close admission by exhausting the protected region. A previously
    // untaken same-page exit must safely target disposable code as well.
    run(TEST, 1, 4);
    for (unsigned i = 64; i < 256; i += 2) run(i, 0, i);
    run(TEST, 0, 37);
    if (banks) {
        CHECK(m.bank_closed && lookup(TEST) && lookup(TEST)->bank);
        CHECK(lookup(DEFERRED) && !lookup(DEFERRED)->bank);
    }
    rotate();
    CHECK(!lookup(DEFERRED));
    run(TEST, 0, 37);
    run(TEST, 1, 4);
    CHECK(m.stats.flush_full >= 5);
    if (banks) CHECK(m.bank_rotations >= 5 && m.bank_retained > 0);
    printf("cache banks=%d rotations=%llu retained=%llu hot path retranslations=%llu\n",
           banks, (unsigned long long)m.bank_rotations,
           (unsigned long long)m.bank_retained, (unsigned long long)rebuilt);

    hv_flush_blocks(&m);
    CHECK(m.nblocks == 0 && !lookup(START) && !lookup(FN) && !lookup(ALT));
    run(START, 1, 16);
    run(START, 0, 23);
    CHECK(lookup(START) && lookup(FN) && lookup(ALT));
    hv_machine_free(&m);
    free(ram);
    return 0;
}
