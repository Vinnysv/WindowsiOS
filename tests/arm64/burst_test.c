// SPDX-License-Identifier: GPL-2.0-or-later
/* Validate translated memory bursts against the per-instruction interpreter.
   Every case uses EL0 page walks. The fault vector and the instruction after
   the burst's continuation are stop points, so we can inspect exact state. */
#include "harness.h"
#include "mmu.h"
#include "translate.h"
#include <stdlib.h>

enum { PAGE = 4096, PC = 0x10000, DATA = 0x20000, NEXT = DATA + PAGE,
       PA = 0x100000, DEVICE = 0x200000, COUNT = 16 };
enum Mapping { HOLE, DENIED, SPLIT, MMIO };
#define DESC(pg,ap) ((PA + (pg)*PAGE) | 0x403u | (ap)<<6)

static HvMachine m;
static HvCpu scalar, fast;
static _Alignas(16384) unsigned char ram[16 * PAGE];
static unsigned char expected[4 * PAGE];
static uint32_t *const program = (void *)(ram + 4 * PAGE);
static unsigned tests, failures, covered;
static int require_burst;

/* Post-indexed stores through x10. Bit 22 selects the corresponding load.
   Include all five displaced guest registers and the link register. */
typedef struct { uint32_t store; unsigned width, pair; } Shape;
static const Shape shapes[] = {
    {0x38001540, 1, 0},  /* strb */
    {0xf8008540, 8, 0},  /* str x */
    {0xa8810140, 16, 1}, /* stp x,x */
    {0x3c810540, 16, 0}, /* str q */
    {0xac810140, 32, 1}, /* stp q,q */
};
static const unsigned reg[COUNT] = {30, 6, 7, 15, 18, 28, 1, 2, 3, 4, 5, 8, 9, 11, 12, 13};

typedef struct { uint64_t off, value; unsigned size, store; } Event;
static Event events[COUNT], reference[COUNT];
static unsigned used, length;

static void observe(uint64_t off, uint64_t value, unsigned size, unsigned store) {
    if (!used) {
        /* Model a text update not yet synchronized by the guest. The
           executing block must keep using its original decoded opcodes. */
        for (unsigned i = 1; i < length; ++i) program[i] = 0xd503201f; /* nop */
    }
    if (used < COUNT) events[used] = (Event){off, value, size, store};
    ++used;
}

static uint64_t dev_read(void *opaque, uint64_t off, unsigned size) {
    (void)opaque;
    uint64_t value = 0x7123000000000000ull + off + size;
    observe(off, value, size, 0);
    return value;
}

static void dev_write(void *opaque, uint64_t off, uint64_t value, unsigned size) {
    (void)opaque;
    observe(off, value, size, 1);
}

static int run(HvCpu *cpu, Shape op, unsigned store, unsigned lane, enum Mapping map) {
    m.slow_mem = cpu == &scalar;
    hv_flush_blocks(&m);
    hv_cpu_reset(cpu, &m);
    cpu->pc_state->last_refill_key = 0; /* independent cold translation for each case */
    seed_cpu(cpu, 9123, DATA + 512);
    cpu->pc = PC;
    cpu->el = cpu->spsel = 0;
    cpu->nzcv = 0xa0000000;
    cpu->cpacr_el1 = 3u << 20;
    cpu->ttbr0_el1 = PA;
    cpu->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    cpu->mair_el1 = 0xff;
    cpu->sctlr_el1 |= 1;
    uint64_t *leaf = (void *)(ram + 2 * PAGE);
    leaf[NEXT / PAGE] = map == HOLE ? 0 : map == DENIED ? DESC(9, store ? 3u : 0u) :
                        map == SPLIT ? DESC(11, 1u) : DEVICE | 0x443u;
    for (unsigned i = 0; i < length; ++i) {
        unsigned a = reg[(i << op.pair) % COUNT];
        unsigned b = op.pair ? reg[(2*i + 1) % COUNT] : 0;
        program[i] = op.store | (!store << 22) | (b << 10) | a;
    }
    program[length] = 0x910013d7; /* add x23, x30, #4 after the burst */
    m.stop_pc = PC + 4 * (length + 1);
    for (unsigned i = 0; i < sizeof expected; ++i) ram[8 * PAGE + i] = i * 37 + i / PAGE + 1;
    cpu->x[10] = NEXT - op.width * lane;
    used = 0;
    memset(events, 0, sizeof events);
    uint64_t pa;
    if (hv_mmu_access(cpu, DATA, HV_ACC_WRITE, 0, &pa)) return 1;
    if (map == DENIED && store && hv_mmu_access(cpu, NEXT, HV_ACC_READ, 0, &pa)) return 1;
    return hv_run(cpu) != HV_EXIT_HALT;
}

static void check(Shape op, unsigned store, unsigned lane, enum Mapping map) {
    ++tests;
    int bad = run(&scalar, op, store, lane, map);
    memcpy(expected, ram + 8 * PAGE, sizeof expected);
    memcpy(reference, events, sizeof events);
    unsigned n = used;
    uint64_t before = m.stats.helper[HV_OP_MEM_BURST];
    bad |= run(&fast, op, store, lane, map);
    uint64_t calls = m.stats.helper[HV_OP_MEM_BURST] - before;
    /* A cold, fully mapped page must refill and retry the native group.
       A genuine cross-page access still needs the compact interpreter. */
    int miss = lane < length && !(map == SPLIT && lane == 0);
    if (calls == 1) ++covered;
    if (require_burst) bad |= calls != (unsigned)miss;
    bad |= compare_cpus("burst", &scalar, &fast);
    bad |= scalar.x[18] != fast.x[18] || scalar.sp_el0 != fast.sp_el0 ||
           scalar.el != fast.el || scalar.spsr_el1 != fast.spsr_el1 ||
           scalar.pc != fast.pc || scalar.elr_el1 != fast.elr_el1 ||
           scalar.far_el1 != fast.far_el1 || scalar.esr_el1 != fast.esr_el1 ||
           memcmp(expected, ram + 8 * PAGE, sizeof expected) ||
           n != used || memcmp(reference, events, sizeof events);
    if (map == HOLE || map == DENIED) {
        unsigned esr = 0x92000000u | store << 6 |
                       (map == HOLE ? HV_FSC_TRANSLATION(3) : HV_FSC_PERMISSION(3));
        bad |= fast.pc != 0x400 || fast.elr_el1 != PC + 4 * lane ||
               fast.esr_el1 != esr || fast.far_el1 != NEXT || fast.x[10] != NEXT;
    } else {
        bad |= fast.pc != m.stop_pc || fast.esr_el1 ||
               fast.x[10] != NEXT + (length - lane) * op.width || fast.x[23] != fast.x[30] + 4;
    }
    if (map == MMIO) {
        bad |= used != length;
        for (unsigned i = 0; i < length; ++i)
            bad |= events[i].off != i * op.width || events[i].size != op.width || events[i].store != store;
    } else bad |= used != 0;
    if (bad) {
        ++failures;
        printf("burst %x length %u store %u lane %u map %u calls %llu ELR %llx FAR %llx ESR %llx\n",
               op.store, length, store, lane, map, (unsigned long long)calls,
               (unsigned long long)fast.elr_el1, (unsigned long long)fast.far_el1,
               (unsigned long long)fast.esr_el1);
    }
}

int main(void) {
    if (hv_machine_init(&m, 4 << 20) || hv_machine_add_ram(&m, PA, sizeof ram, ram, 0) ||
        hv_machine_add_mmio(&m, DEVICE, PAGE, NULL, dev_read, dev_write, "burst test")) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    m.stop_pc2 = 0x400;
    m.stats_interval = 1;
    require_burst = getenv("HV_REQUIRE_BURST") && atoi(getenv("HV_REQUIRE_BURST"));
    uint64_t *root = (void *)ram, *mid = (void *)(ram + PAGE), *leaf = (void *)(ram + 2 * PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2 * PAGE) | 3;
    leaf[PC / PAGE] = DESC(4, 3u);
    leaf[DATA / PAGE] = DESC(8, 1u);
    for (unsigned store = 0; store <= 1; ++store) {
        for (length = 4; length <= COUNT; ++length) {
            check(shapes[1], store, 0, MMIO);
            if (length != 4 && length != 5 && length != COUNT) continue;
            for (unsigned k = 0; k < sizeof shapes / sizeof shapes[0]; ++k) {
                for (unsigned i = 0; i < length; ++i) {
                    check(shapes[k], store, i, HOLE);
                    check(shapes[k], store, i, DENIED);
                }
                check(shapes[k], store, length / 2, SPLIT);
                check(shapes[k], store, 0, SPLIT);
                check(shapes[k], store, length, SPLIT);
            }
        }
    }
    hv_machine_free(&m);
    printf("%u memory burst comparisons, %u compact fallbacks, %u failures\n", tests, covered, failures);
    return failures != 0;
}
