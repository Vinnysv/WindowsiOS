// SPDX-License-Identifier: GPL-2.0-or-later
/* EL0 differential tests for counted and indexed loops and frame accesses.
   The scalar path and the optimized path see identical page tables. Halt
   on the instruction after the trial or on synchronous exception entry. */
#include "harness.h"
#include "mmu.h"
#include <stdlib.h>

__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global cf_post,cf_wide,cf_index,cf_push,cf_pop,cf_done\n"
    "cf_post:\n"
    "add x2,x2,#1\n"
    "add x1,x1,#1\n"
    "cmp x3,x1\n"
    "strb w2,[x0],#1\n"
    "b.ne cf_post\n"
    "b cf_done\n"
    "cf_wide:\n"
    "add x1,x1,#1\n"
    "cmp x1,x3\n"
    "str x1,[x0],#8\n"
    "b.ne cf_wide\n"
    "b cf_done\n"
    "cf_index:\n"
    "ldr x3,[x15,x2,lsl #3]\n"
    "add x3,x3,#5\n"
    "str x3,[x15,x2,lsl #3]\n"
    "add x2,x2,#1\n"
    "cmp x2,x4\n"
    "b.ne cf_index\n"
    "b cf_done\n"
    "cf_push:\n"
    "stp x29,x30,[sp,#-32]!\n"
    "mov x29,sp\n"
    "stp x19,x20,[sp,#16]\n"
    "b cf_done\n"
    "cf_pop:\n"
    "ldp x19,x20,[sp,#16]\n"
    "ldp x28,x30,[sp],#32\n"
    "b cf_done\n"
    "cf_done: nop\n"
    ".popsection\n");

extern const char cf_post[], cf_wide[], cf_index[], cf_push[], cf_pop[], cf_done[];
enum { PAGE = 4096, CODE = 0x10000, NEXT = 0x21000, PA = 0x100000, VECTOR = 0x400 };
#define PC(sym) (CODE + (uintptr_t)(sym) - (uintptr_t)cf_post)
#define DESC(pg, ap) ((PA + (pg) * PAGE) | 0x403u | ((ap) << 6))
enum Mapping { MISSING, DENIED, SPLIT, LINEAR };
static HvMachine m;
static HvCpu scalar, fast;
static _Alignas(16384) unsigned char ram[16 * PAGE];
static unsigned char expected[4 * PAGE];
static unsigned tests, failed;
static uint64_t hits, misses;

static int run(HvCpu *cpu, uint64_t entry, uint64_t first, unsigned trips, enum Mapping map) {
    hv_cpu_reset(cpu, &m);
    seed_cpu(cpu, 91, NEXT - 512);
    cpu->pc = entry;
    cpu->el = cpu->spsel = 0;
    cpu->nzcv = 0xa0000000;
    cpu->cpacr_el1 = 3u << 20;
    cpu->ttbr0_el1 = PA;
    cpu->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    cpu->mair_el1 = 0xff;
    cpu->sctlr_el1 |= 1;
    uint64_t *leaf = (void *)(ram + 2 * PAGE);
    leaf[NEXT / PAGE] = map == MISSING ? 0 : map == DENIED ? DESC(9, entry == PC(cf_pop) ? 0 : 3) :
                        map == SPLIT ? DESC(11, 1) : DESC(9, 1);
    for (unsigned i = 0; i < sizeof expected; ++i)
        ram[8 * PAGE + i] = (i * 13 + 19 * (i / PAGE) + 3) & 255;
    cpu->x[0] = first;
    cpu->x[1] = 0;
    cpu->x[2] = entry == PC(cf_index) ? 0 : 23;
    cpu->x[3] = cpu->x[4] = trips;
    cpu->x[15] = first;
    if (entry == PC(cf_push)) cpu->sp = first + 32;
    if (entry == PC(cf_pop)) cpu->sp = first;

    /* Prepopulate both valid entries, including a read-only translation
       when the write is denied. The first write must honor that distinction. */
    uint64_t pa;
    if (hv_mmu_access(cpu, NEXT - PAGE, HV_ACC_WRITE, 0, &pa)) return 1;
    if (map >= SPLIT && hv_mmu_access(cpu, NEXT, HV_ACC_WRITE, 0, &pa)) return 1;
    if (map == DENIED && entry != PC(cf_pop) && hv_mmu_access(cpu, NEXT, HV_ACC_READ, 0, &pa)) return 1;
    return hv_run(cpu) != HV_EXIT_HALT;
}

static void check(uint64_t entry, unsigned trips, unsigned room, enum Mapping map, unsigned stop) {
    ++tests;
    uint64_t first = NEXT - room;
    m.stop_pc = stop ? entry + 4 * stop : PC(cf_done);
    m.slow_mem = 1;
    hv_flush_blocks(&m);
    int bad = run(&scalar, entry, first, trips, map);
    memcpy(expected, ram + 8 * PAGE, sizeof expected);
    m.slow_mem = 0;
    hv_flush_blocks(&m);
    bad |= run(&fast, entry, first, trips, map);
    bad |= compare_cpus("counted fault", &scalar, &fast);
    bad |= scalar.x[18] != fast.x[18] || scalar.sp_el0 != fast.sp_el0 ||
           scalar.spsr_el1 != fast.spsr_el1 || scalar.el != fast.el ||
           scalar.pc != fast.pc || scalar.elr_el1 != fast.elr_el1 ||
           scalar.far_el1 != fast.far_el1 || scalar.esr_el1 != fast.esr_el1 ||
           memcmp(expected, ram + 8 * PAGE, sizeof expected) != 0;
#ifdef HV_CPU_PROFILE
    if (entry == PC(cf_post) || entry == PC(cf_wide)) {
        hits += fast.profile[3];
        misses += fast.profile[4];
        /* Only the mapped prefix of a byte run may complete natively.
           The first access to the next page must take the fault path. */
        if (trips <= 17 && map < SPLIT && fast.pc == VECTOR) {
            unsigned prefix = entry == PC(cf_post) && room != 0;
            bad |= fast.profile[3] != prefix || !fast.profile[4];
        }
        if (stop) bad |= fast.profile[3] != 0;
    }
#endif
    unsigned bytes = entry == PC(cf_post) ? trips : (entry == PC(cf_push) || entry == PC(cf_pop)) ? 32 : 8 * trips;
    if (!stop && map < SPLIT && bytes > room) {
        int write = entry != PC(cf_pop) && !(entry == PC(cf_index) && map == MISSING);
        uint32_t esr = 0x92000000u | (write << 6) |
                       (map == MISSING ? HV_FSC_TRANSLATION(3) : HV_FSC_PERMISSION(3));
        uint64_t pc = entry, far = NEXT;
        if (entry == PC(cf_post)) pc += 12;
        if (entry == PC(cf_wide) || (entry == PC(cf_index) && write)) pc += 8;
        if (entry == PC(cf_push) && room) pc += 8;
        if (entry == PC(cf_pop)) far = first + 16;
        bad |= fast.pc != VECTOR || fast.elr_el1 != pc || fast.esr_el1 != esr || fast.far_el1 != far;
        if (entry == PC(cf_post)) {
            bad |= fast.x[0] != NEXT || fast.x[1] != room + 1;
            for (unsigned j = 0; j < room; ++j) bad |= ram[9 * PAGE - room + j] != 24 + j;
        }
        if (entry == PC(cf_push)) bad |= fast.sp_el0 != (room ? first : first + 32);
    } else {
        bad |= fast.pc != m.stop_pc || fast.esr_el1 != 0;
        if (!stop && entry == PC(cf_push)) bad |= fast.sp != first || fast.x[29] != first;
        if (!stop && entry == PC(cf_pop)) bad |= fast.sp != first + 32;
    }
    if (bad) {
        ++failed;
        printf("counted test entry %lx trips %u room %u map %u stop %u pc %lx ELR %lx FAR %lx ESR %lx\n",
               (unsigned long)entry, trips, room, map, stop, (unsigned long)fast.pc,
               (unsigned long)fast.elr_el1, (unsigned long)fast.far_el1, (unsigned long)fast.esr_el1);
    }
}

int main(void) {
    if (hv_machine_init(&m, 4 << 20) || hv_machine_add_ram(&m, PA, sizeof ram, ram, 0)) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    m.stop_pc2 = VECTOR;
    if (PC(cf_done) + 4 > CODE + PAGE) return 1;
    memcpy(ram + 4 * PAGE, cf_post, PC(cf_done) - CODE + 4);
    uint64_t *root = (void *)ram, *mid = (void *)(ram + PAGE), *leaf = (void *)(ram + 2 * PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2 * PAGE) | 3;
    leaf[CODE / PAGE] = DESC(4, 3);
    leaf[NEXT / PAGE - 1] = DESC(8, 1);
    for (int map = MISSING; map <= LINEAR; ++map) {
        for (unsigned lane = 0; lane <= 17; ++lane) {
            check(PC(cf_post), 17, lane, map, 0);
            check(PC(cf_wide), 17, 8 * lane, map, 0);
            check(PC(cf_index), 17, 8 * lane, map, 0);
        }
        for (unsigned lane = 0; lane <= 2; ++lane) {
            check(PC(cf_push), 0, 16 * lane, map, 0);
            check(PC(cf_pop), 0, 16 * lane, map, 0);
        }
        check(PC(cf_post), 65, 64, map, 0);
        check(PC(cf_wide), 8, 7, map, 0);
        check(PC(cf_wide), 8, 63, map, 0);
    }
    check(PC(cf_post), 17, 24, LINEAR, 3);
    check(PC(cf_wide), 17, 136, LINEAR, 2);
    check(PC(cf_index), 17, 136, LINEAR, 2);
    check(PC(cf_push), 0, 32, LINEAR, 2);
    check(PC(cf_pop), 0, 32, LINEAR, 1);
    if (getenv("HV_REQUIRE_PROFILE") && (!hits || !misses)) ++failed;
    printf("%u counted, indexed and frame checks, %u failures (fast %llu, fallback %llu)\n",
           tests, failed, (unsigned long long)hits, (unsigned long long)misses);
    hv_machine_free(&m);
    return failed != 0;
}
