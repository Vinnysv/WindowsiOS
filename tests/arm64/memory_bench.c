// SPDX-License-Identifier: GPL-2.0-or-later
/* Synthetic EL0 memory workloads. Guest pages are shuffled across a common
   pool of 4 KiB frames. Warm the code and translations before measurement,
   and exclude setup, reference checks and CPU reset from the elapsed time. */
#include "harness.h"
#include <inttypes.h>
#include <stdlib.h>
#include <time.h>

/* Byte budgets for HS loops represent additional bytes after the first
   complete block. Check the underflow result and flags as well as the copy. */
__asm__(
    ".pushsection .rodata\n"
    ".balign 16\n"
    ".global memory_pair, memory_structure, memory_lsl, memory_uxtw, memory_done\n"
    "memory_pair:\n"
    "ldp q0,q1,[x0]\n"
    "ldp q2,q3,[x0,#32]\n"
    "prfm pldl1keep,[x0,#512]\n"
    "ldp q4,q5,[x0,#64]\n"
    "ldp q6,q7,[x0,#96]\n"
    "add x0,x0,#128\n"
    "stp q0,q1,[x1]\n"
    "stp q2,q3,[x1,#32]\n"
    "stp q4,q5,[x1,#64]\n"
    "stp q6,q7,[x1,#96]\n"
    "add x1,x1,#128\n"
    "subs x2,x2,#128\n"
    "b.hs memory_pair\n"
    "b memory_done\n"
    "memory_structure:\n"
    "ld1 {v0.16b-v3.16b},[x0],#64\n"
    "prfm pldl1strm,[x0,#384]\n"
    "ld1 {v4.16b-v7.16b},[x0],#64\n"
    "st1 {v0.16b-v3.16b},[x1],#64\n"
    "st1 {v4.16b-v7.16b},[x1],#64\n"
    "subs x2,x2,#128\n"
    "b.hs memory_structure\n"
    "b memory_done\n"
    "memory_lsl:\n"
    "ldr w8,[x22,x8,lsl #2]\n"
    "subs w9,w9,#1\n"
    "b.ne memory_lsl\n"
    "b memory_done\n"
    "memory_uxtw:\n"
    "ldr w8,[x22,w8,uxtw #2]\n"
    "subs w9,w9,#1\n"
    "b.ne memory_uxtw\n"
    "memory_done: nop\n"
    ".popsection\n");
extern const char memory_pair[], memory_structure[], memory_lsl[], memory_uxtw[], memory_done[];

enum {
    PAGE = 4096, MIB = 1 << 20, BYTES = 32 * MIB, PAGES = BYTES / PAGE,
    PA = 128 * MIB, CODE = 0x20000, SRC = 4 * MIB, DST = SRC + BYTES,
    DATA_FRAME = 64, TEXT_FRAME = 40, LINES = BYTES / 64, FILL = 0xda
};
#define ENTRY(label) (CODE + (uintptr_t)(label) - (uintptr_t)memory_pair)
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint8_t ram[(DATA_FRAME + 2 * PAGES + 4) * PAGE];
static uint32_t frames[2 * PAGES], order[LINES], reference[BYTES / sizeof(uint32_t)];

static uint32_t random_word(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    return *state = x ^ (x << 5);
}

static uint8_t *data_page(unsigned index) {
    return ram + (DATA_FRAME + frames[index]) * PAGE;
}

static int map_ram(void) {
    if (hv_machine_init(&machine, 8 * MIB) ||
        hv_machine_add_ram(&machine, PA, sizeof ram, ram, 0)) return 1;
    machine.stop_pc = ENTRY(memory_done);
    machine.stop_pc2 = 0x400; /* synchronous exception from EL0 */
    if (machine.stop_pc + 4 > CODE + PAGE) return 1;
    memcpy(ram + TEXT_FRAME * PAGE, memory_pair, machine.stop_pc + 4 - CODE);
    uint64_t *root = (void *)ram, *mid = (void *)(ram + PAGE);
    uint64_t *leaf = (void *)(ram + 2 * PAGE);
    root[0] = (PA + PAGE) | 3;
    for (unsigned i = 0; i < (DST + BYTES) >> 21; i++)
        mid[i] = (PA + (2 + i) * PAGE) | 3;
    leaf[CODE / PAGE] = (PA + TEXT_FRAME * PAGE) | 0x4c3u; /* EL0 RX */
    uint32_t seed = 73;
    for (unsigned i = 0; i < 2 * PAGES; i++) {
        unsigned j = random_word(&seed) % (i + 1);
        frames[i] = frames[j];
        frames[j] = i;
    }
    for (unsigned i = 0; i < 2 * PAGES; i++) {
        uint64_t frame = PA + (DATA_FRAME + frames[i]) * PAGE;
        uint64_t mode = i < PAGES ? 0x4c3u : 0x443u; /* source RO, destination RW */
        leaf[SRC / PAGE + i] = frame | mode | (1ull << 54);
    }
    memset(ram + (DATA_FRAME - 1) * PAGE, FILL, PAGE);
    memset(ram + (DATA_FRAME + 2 * PAGES) * PAGE, FILL, PAGE);
    return 0;
}

static void reset(void) {
    hv_cpu_reset(&cpu, &machine);
    cpu.el = cpu.spsel = 0;
    cpu.sp = DST + BYTES;
    cpu.cpacr_el1 = 3u << 20;
    cpu.ttbr0_el1 = PA;
    cpu.tcr_el1 = 25 | (1u << 23) | (5ull << 32);
    cpu.mair_el1 = 0xff;
    cpu.sctlr_el1 |= 1;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static uint64_t elapsed(const char *label, const char *name) {
    cpu.pc = ENTRY(label);
    uint64_t start = now_ns();
    int ret = hv_run(&cpu);
    uint64_t ns = now_ns() - start;
    if (!ns || ret != HV_EXIT_HALT || cpu.pc != machine.stop_pc ||
        cpu.esr_el1 || cpu.sp != DST + BYTES) {
        fprintf(stderr, "%s halt=%d pc=%" PRIx64 " esr=%" PRIx64 "\n",
                name, ret, cpu.pc, cpu.esr_el1);
        exit(1);
    }
    return ns;
}

static void install_source(void) {
    for (unsigned i = 0; i < PAGES; i++)
        memcpy(data_page(i), (const uint8_t *)reference + i * PAGE, PAGE);
}

static void validate(const char *name, unsigned src, unsigned dest, unsigned size) {
    uint8_t page[PAGE];
    for (unsigned i = 0; i < PAGES; i++) {
        unsigned pos = i * PAGE;
        unsigned lo = dest > pos ? dest - pos : 0;
        unsigned hi = dest + size > pos ? dest + size - pos : 0;
        if (hi > PAGE) hi = PAGE;
        memset(page, FILL, PAGE);
        if (lo < hi)
            memcpy(page + lo, (const uint8_t *)reference + (pos + lo - dest + src), hi - lo);
        if (memcmp(data_page(i), (const uint8_t *)reference + pos, PAGE) ||
            memcmp(data_page(PAGES + i), page, PAGE)) {
            fprintf(stderr, "%s incorrect data at virtual page %u\n", name, i);
            exit(1);
        }
    }
    memset(page, FILL, PAGE);
    if (memcmp(page, ram + (DATA_FRAME - 1) * PAGE, PAGE) ||
        memcmp(page, ram + (DATA_FRAME + 2 * PAGES) * PAGE, PAGE)) {
        fprintf(stderr, "%s modified guard page\n", name);
        exit(1);
    }
}

static void measure_copy(const char *name, const char *label, unsigned src, unsigned dest) {
    unsigned size = src || dest ? BYTES - PAGE : BYTES;
    uint64_t samples[3];
    reset();
    for (int i = -1; i < 3; i++) {
        for (unsigned p = PAGES; p < 2 * PAGES; p++) memset(data_page(p), FILL, PAGE);
        cpu.x[0] = SRC + src;
        cpu.x[1] = DST + dest;
        cpu.x[2] = size - 128;
        uint64_t ns = elapsed(label, name);
        if (cpu.x[0] != SRC + src + size || cpu.x[1] != DST + dest + size ||
            cpu.x[2] != UINT64_MAX - 127 || cpu.nzcv != 0x80000000u) {
            fprintf(stderr, "%s incorrect pointer, byte budget or final flags\n", name);
            exit(1);
        }
        validate(name, src, dest, size);
        if (i >= 0) samples[i] = ns;
    }
    uint64_t a = samples[0], b = samples[1], c = samples[2];
    uint64_t median = (a < b) ? (b < c ? b : (a < c ? c : a)) :
                                (a < c ? a : (b < c ? c : b));
    printf("METRIC %s %.6f MiB/s\n", name, (double)size * 1e9 / (MIB * (double)median));
}

static void measure_chain(const char *name, const char *label) {
    reset();
    cpu.x[22] = SRC;
    cpu.x[8] = order[0] * 16;
    cpu.x[9] = LINES + 17;
    elapsed(label, name);
    if (cpu.x[8] != order[17] * 16) {
        fprintf(stderr, "%s failed partial-cycle validation\n", name);
        exit(1);
    }
    cpu.x[9] = 4 * LINES;
    uint64_t ns = elapsed(label, name);
    if (cpu.x[8] != order[17] * 16 || cpu.x[9] || cpu.x[22] != SRC ||
        cpu.nzcv != 0x60000000u) {
        fprintf(stderr, "%s incorrect final chain state\n", name);
        exit(1);
    }
    validate(name, 0, 0, 0);
    printf("METRIC %s %.6f ns\n", name, (double)ns / (4 * LINES));
}

int main(void) {
    if (map_ram()) return 1;
    uint32_t seed = 37;
    for (unsigned i = 0; i < BYTES / sizeof(uint32_t); i++)
        reference[i] = random_word(&seed);
    install_source();
    measure_copy("mem_pair", memory_pair, 0, 0);
    measure_copy("mem_struct", memory_structure, 128, 640);
    measure_copy("mem_unaligned", memory_structure, 3, 19);

    seed = 123;
    for (unsigned i = 0; i < LINES; i++) {
        unsigned j = random_word(&seed) % (i + 1);
        order[i] = order[j];
        order[j] = i;
    }
    for (unsigned i = 0; i < LINES; i++)
        reference[order[i] * 16] = 16 * order[(i + 1) % LINES];
    install_source();
    for (unsigned p = PAGES; p < 2 * PAGES; p++) memset(data_page(p), FILL, PAGE);
    measure_chain("mem_lsl", memory_lsl);
    measure_chain("mem_uxtw", memory_uxtw);
    hv_machine_free(&machine);
    return 0;
}
