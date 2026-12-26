// SPDX-License-Identifier: GPL-2.0-or-later
/* Compare optimized code against forced scalar helpers at the first fault.
   Both execute real EL0 instructions through the stage-1 page walker. Stop
   at vector entry, before an exception handler can alter guest state. */
#include "harness.h"
#include "mmu.h"

/* These are guest instructions. Copy them into the mapped guest text page
   so the guest and host addresses are unrelated. */
__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global probe_index,probe_last_load,probe_region,probe_stream,probe_copy,probe_pair\n"
    ".global probe_exclusive,probe_release,probe_done\n"
    "probe_index:\n"
    "add x12,x12,#1\n"
    "cmp x12,#17\n"
    "b.eq probe_done\n"
    "add x13,x10,x12\n"
    "ldrb w14,[x13,#1]\n"
    "cbz w14,probe_index\n"
    "ldrb w15,[x13,#32]\n"
    "ldrb w16,[x13,#64]\n"
    "ldrb w17,[x13,#96]\n"
    "ldrb w1,[x13,#128]\n"
    "ldrb w4,[x13,#160]\n"
    "probe_last_load: ldrb w13,[x13,#256]\n"
    "add w14,w14,w15\n"
    "add w15,w16,w17\n"
    "add w13,w1,w13\n"
    "add w14,w14,w15\n"
    "add w13,w4,w13\n"
    "sub w13,w13,w14\n"
    "add w0,w13,#7\n"
    "b probe_index\n"
    "probe_region:\n"
    "str x15,[x10]\n"
    "add x6,x15,#1\n"
    "str x6,[x10,#8]\n"
    "eor x7,x6,x15\n"
    "str x7,[x10,#16]\n"
    "adds x18,x7,x6\n"
    "str x18,[x10,#24]\n"
    "adc x28,x18,x7\n"
    "str x28,[x10,#32]\n"
    "b probe_done\n"
    "probe_stream:\n"
    "strb w2,[x10],#1\n"
    "add x2,x2,#1\n"
    "subs x3,x3,#1\n"
    "b.ne probe_stream\n"
    "b probe_done\n"
    "probe_copy:\n"
    "ldp q0,q1,[x11],#32\n"
    "probe_pair: stp q0,q1,[x10],#32\n"
    "subs x3,x3,#1\n"
    "b.ne probe_copy\n"
    "b probe_done\n"
    "probe_exclusive:\n"
    "ldaxr x4,[x10]\n"
    "add x4,x4,#1\n"
    "probe_release: stlxr w5,x4,[x10]\n"
    "b probe_done\n"
    "probe_done: nop\n"
    ".popsection\n");

extern const char probe_index[], probe_last_load[], probe_region[], probe_stream[],
                  probe_copy[], probe_pair[], probe_exclusive[], probe_release[], probe_done[];

enum { PAGE = 4096, CODE = 0x10000, DATA = 0x20000, NEXT = DATA + PAGE, PA = 0x100000 };
#define PC(sym) (CODE + (uintptr_t)(sym) - (uintptr_t)probe_index)
#define DESC(pg, ap) ((PA + (pg) * PAGE) | 0x403u | ((ap) << 6))
static HvMachine m;
static HvCpu scalar, fast;
static _Alignas(16384) unsigned char ram[16 * PAGE];
static unsigned char before[4 * PAGE];
static int tests, failed;

enum Mapping { MISSING, DENIED, SPLIT, LINEAR };

static int execute(HvCpu *cpu, uint64_t entry, unsigned lane, enum Mapping map) {
    hv_cpu_reset(cpu, &m);
    seed_cpu(cpu, 47, DATA + 512);
    cpu->pc = entry;
    cpu->el = cpu->spsel = 0;
    cpu->cpacr_el1 = 3u << 20;
    cpu->ttbr0_el1 = PA;
    cpu->tcr_el1 = 25 | 1u << 23 | 5ull << 32; /* 39 bits, 4 KiB, TTBR0 */
    cpu->mair_el1 = 0xff;
    cpu->sctlr_el1 |= 1;
    uint64_t *leaf = (void *)(ram + 2 * PAGE);
    int indexed = entry == PC(probe_index);
    leaf[NEXT / PAGE] = map == MISSING ? 0 : map == DENIED ? DESC(9, indexed ? 0 : 3) :
                        map == SPLIT ? DESC(11, 1) : DESC(9, 1);
    for (unsigned i = 0; i < 4 * PAGE; ++i) ram[8 * PAGE + i] = (i * 13 + 11 * (i / PAGE) + 5) & 255;
    cpu->x[2] = 23;
    cpu->x[3] = 32;
    cpu->x[11] = DATA;
    cpu->x[12] = 0;
    if (indexed) {
        cpu->x[10] = NEXT - 256;
        memset(ram + 9 * PAGE - 254, 0, 16);
        if (lane) ram[9 * PAGE - 255 + lane] = 1;
    } else {
        unsigned stride = entry == PC(probe_copy) ? 32 : entry == PC(probe_stream) ? 1 : 8;
        cpu->x[10] = NEXT - stride * lane;
    }
    /* Prewarm the allowed mappings. A valid read tag on a read-only page
       must never authorize the store half of a region or LL/SC sequence. */
    uint64_t pa;
    if (hv_mmu_access(cpu, DATA, HV_ACC_WRITE, 0, &pa)) return 1;
    if ((map >= SPLIT || (map == DENIED && !indexed)) &&
        hv_mmu_access(cpu, NEXT, HV_ACC_READ, 0, &pa)) return 1;
    return hv_run(cpu) != HV_EXIT_HALT;
}

static void check(uint64_t entry, unsigned lane, enum Mapping map) {
    tests++;
    m.slow_mem = 1;
    hv_flush_blocks(&m);
    int bad = execute(&scalar, entry, lane, map);
    memcpy(before, ram + 8 * PAGE, sizeof before);
    m.slow_mem = 0;
    hv_flush_blocks(&m);
    bad |= execute(&fast, entry, lane, map);
    bad |= compare_cpus("fault", &scalar, &fast);
    bad |= scalar.x[18] != fast.x[18] || scalar.sp_el0 != fast.sp_el0 ||
           scalar.spsr_el1 != fast.spsr_el1 || scalar.excl_addr != fast.excl_addr ||
           scalar.el != fast.el || scalar.pc != fast.pc || scalar.elr_el1 != fast.elr_el1 ||
           scalar.far_el1 != fast.far_el1 || scalar.esr_el1 != fast.esr_el1 ||
           memcmp(before, ram + 8 * PAGE, sizeof before) != 0;
    int indexed = entry == PC(probe_index);
    int fault = map < SPLIT && (!indexed || lane != 0);
    uint64_t elr = entry;
    if (indexed) elr = PC(probe_last_load);
    if (entry == PC(probe_region)) elr += 8 * lane;
    if (entry == PC(probe_copy)) elr = PC(probe_pair);
    if (entry == PC(probe_exclusive) && map == DENIED) elr = PC(probe_release);
    int write = !indexed && !(entry == PC(probe_exclusive) && map == MISSING);
    uint32_t esr = 0x92000000u | (write << 6) |
                   (map == MISSING ? HV_FSC_TRANSLATION(3) : HV_FSC_PERMISSION(3));
    if (fault) {
        bad |= fast.pc != 0x400 || fast.elr_el1 != elr || fast.esr_el1 != esr ||
               fast.far_el1 != NEXT + (indexed ? lane : 0);
        if (entry == PC(probe_stream)) {
            bad |= fast.x[10] != NEXT || fast.x[3] != 32 - lane;
            for (unsigned i = 0; i < lane; ++i) bad |= ram[9 * PAGE - lane + i] != 23 + i;
        }
    } else {
        bad |= fast.pc != PC(probe_done) || fast.esr_el1 != 0;
        if (indexed) bad |= fast.x[12] != 17;
    }
    if (bad) {
        ++failed;
        printf("fault test entry %lx lane %u map %u pc %lx ELR %lx FAR %lx ESR %lx\n",
               (unsigned long)entry, lane, map, (unsigned long)fast.pc, (unsigned long)fast.elr_el1,
               (unsigned long)fast.far_el1, (unsigned long)fast.esr_el1);
    }
}

int main(void) {
    if (hv_machine_init(&m, 4 << 20) || hv_machine_add_ram(&m, PA, sizeof ram, ram, 0)) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    m.stop_pc = PC(probe_done);
    m.stop_pc2 = 0x400;
    if (m.stop_pc + 4 > CODE + PAGE) return 1;
    memcpy(ram + 4 * PAGE, probe_index, m.stop_pc - CODE + 4);
    uint64_t *root = (void *)ram, *mid = (void *)(ram + PAGE), *leaf = (void *)(ram + 2 * PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2 * PAGE) | 3;
    leaf[CODE / PAGE] = DESC(4, 3);
    leaf[DATA / PAGE] = DESC(8, 1);
    for (int map = MISSING; map <= LINEAR; ++map) {
        for (unsigned lane = 0; lane <= 16; ++lane) check(PC(probe_index), lane, map);
        for (unsigned lane = 0; lane < 5; ++lane) check(PC(probe_region), lane, map);
        for (unsigned lane = 0; lane < 18; ++lane) check(PC(probe_stream), lane, map);
        for (unsigned lane = 0; lane < 10; ++lane) check(PC(probe_copy), lane, map);
        if (map <= DENIED) check(PC(probe_exclusive), 0, map);
    }
    printf("%d guard and fault comparisons, %d failures\n", tests, failed);
    return failed != 0;
}
