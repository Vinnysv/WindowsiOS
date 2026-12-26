// SPDX-License-Identifier: GPL-2.0-or-later
/* Execute one compiled EL0 loop against multiple backing layouts. The
   independent machine uses scalar memory helpers for the same instructions.
   Both stop at the data-abort vector before running a guest handler. */
#include "harness.h"
#include "mmu.h"

/* The first byte determines whether this lap accesses the remaining rows.
   A live address, a reserved guest register and conditional backedges
   exercise both cleanup and the compiler's mapping of branch destinations. */
__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global split_entry,split_wide,split_scaled,split_done\n"
    "split_entry:\n"
    "add x12,x12,#1\n"
    "cmp x12,#33\n"
    "b.eq split_done\n"
    "add x13,x10,x12\n"
    "ldrb w14,[x13]\n"
    "cbz w14,split_entry\n"
    "ldrb w15,[x13,#16]\n"
    "ldrb w16,[x13,#384]\n"
    "add x0,x0,x16\n"
    "ldrb w17,[x13,#392]\n"
    "eor x15,x15,x17\n"
    "split_wide: ldr x1,[x13,#1152]\n"
    "add x0,x0,x1\n"
    "tbz x15,#1,split_entry\n"
    "add x0,x0,x15\n"
    "b split_entry\n"
    "split_scaled:\n"
    "add x12,x12,#2\n"
    "cmp x12,#17\n"
    "b.hs split_done\n"
    "add x13,x10,x12,lsl #3\n"
    "ldur x15,[x13,#-240]\n"
    "ldp x3,x4,[x13,#-208]\n"
    "tbnz x15,#5,split_scaled\n"
    "ldr x14,[x13,#768]\n"
    "ldp x1,x2,[x13,#112]\n"
    "add x0,x0,x14\n"
    "eor x0,x0,x1\n"
    "add x0,x0,x2\n"
    "b split_scaled\n"
    ".global split_bytes\n"
    "split_bytes:\n"
    "add x12,x12,#1\n"
    "cmp x12,#33\n"
    "b.eq split_done\n"
    "add x13,x10,x12\n"
    "ldrb w14,[x13]\n"
    "cbz w14,split_bytes\n"
    "ldursb x15,[x13,#-3]\n"
    "ldrsb w16,[x13,#12]\n"
    "ldrb w13,[x13,#24]\n"
    "add x0,x0,x15\n"
    "add x0,x0,x16\n"
    "eor x0,x0,x13\n"
    "b split_bytes\n"
    "split_done: nop\n"
    ".popsection\n");

extern const char split_entry[], split_wide[], split_scaled[], split_done[], split_bytes[];
enum { PAGE = 4096, PA = 0x100000, CODE = 0x10000, DATA = 0x20000, NEXT = DATA + PAGE };
enum Layout { LINEAR, FORWARD, BACKWARD, MISSING, DENIED };
#define VA(sym) (CODE + (uintptr_t)(sym) - (uintptr_t)split_entry)
#define DESC(pg,ap) ((PA + PAGE * (pg)) | 0x403u | ((ap) << 6))

typedef struct {
    HvMachine m;
    HvCpu cpu;
    _Alignas(16384) unsigned char ram[16 * PAGE];
} System;
static System scalar, optimized;
static unsigned tests, failed, polls;
static uint64_t hits[3];

static int init(System *s, int slow) {
    if (hv_machine_init(&s->m, 4 << 20) ||
        hv_machine_add_ram(&s->m, PA, sizeof s->ram, s->ram, 0)) return 1;
    s->m.slow_mem = slow;
    s->m.stop_pc = VA(split_done);
    s->m.stop_pc2 = 0x400;
    if (s->m.stop_pc + 4 > CODE + PAGE) return 1;
    memcpy(s->ram + 4 * PAGE, split_entry, s->m.stop_pc + 4 - CODE);
    uint64_t *l1 = (void *)s->ram, *l2 = (void *)(s->ram + PAGE), *l3 = (void *)(s->ram + PAGE * 2);
    l1[0] = (PA + PAGE) | 3;
    l2[0] = (PA + PAGE * 2) | 3;
    l3[CODE / PAGE] = DESC(4, 3);
    l3[DATA / PAGE] = DESC(10, 3);
    return 0;
}

/* Reuse the code and translation cache, even when the second page moves.
   A deliberately different byte pattern on every physical page detects
   accidentally using the first page's displacement for both. */
static int prepare(System *s, enum Layout layout, unsigned edge, unsigned skip) {
    HvCpu *c = &s->cpu;
    hv_cpu_reset(c, &s->m);
    seed_cpu(c, 123 + edge, DATA + 128);
    c->nzcv = 0xb0000000u;
    c->el = c->spsel = 0;
    c->pc = CODE;
    c->ttbr0_el1 = PA;
    c->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    c->mair_el1 = 0xff;
    c->sctlr_el1 |= 1;
    c->cpacr_el1 = 3u << 20;
    c->x[10] = NEXT - edge;
    c->x[12] = 0;
    unsigned hi = layout == FORWARD ? 14 : layout == BACKWARD ? 8 : 11;
    uint64_t *leaf = (void *)(s->ram + 2 * PAGE);
    leaf[NEXT / PAGE] = layout == MISSING ? 0 : DESC(hi, layout == DENIED ? 0 : 3);
    for (unsigned i = 8 * PAGE; i < 16 * PAGE; i++)
        s->ram[i] = (uint8_t)(29 * i + 67 * (i / PAGE) + 9);
    /* skip 0 includes every load, skip 32 skips the entire conditional
       body. Other cases include a taken conditional after the first hit. */
    for (unsigned lane = 1; lane <= 32; ++lane) {
        unsigned offset = edge > lane ? 11 * PAGE - edge + lane : hi * PAGE + lane - edge;
        s->ram[offset] = lane <= skip || (skip && lane > skip + 1 && (lane & 1)) ? 0 : 1;
    }
    uint64_t pa;
    if (hv_mmu_access(c, DATA, HV_ACC_READ, 0, &pa)) return 1;
    return layout < MISSING && hv_mmu_access(c, NEXT, HV_ACC_READ, 0, &pa);
}

static int mismatch(void) {
    HvCpu *a = &scalar.cpu, *b = &optimized.cpu;
    return compare_cpus("split", a, b) || a->x[18] != b->x[18] ||
           a->pc != b->pc || a->el != b->el || a->sp_el0 != b->sp_el0 ||
           a->spsel != b->spsel || a->spsr_el1 != b->spsr_el1 ||
           a->esr_el1 != b->esr_el1 || a->far_el1 != b->far_el1 ||
           a->elr_el1 != b->elr_el1 || a->excl_addr != b->excl_addr ||
           memcmp(scalar.ram + 8 * PAGE, optimized.ram + 8 * PAGE, 8 * PAGE);
}

static int run_both(void) {
    return hv_run(&scalar.cpu) != HV_EXIT_HALT || hv_run(&optimized.cpu) != HV_EXIT_HALT ||
           mismatch();
}

/* Move the seam through overlapping signed/unsigned streams and exercise
   both possible parities of the first virtual page. */
static void byte_case(enum Layout layout, unsigned edge, int odd) {
    tests++;
    int bad = prepare(&scalar, layout, edge, 3) || prepare(&optimized, layout, edge, 3);
    System *systems[2] = {&scalar,&optimized};
    for (int i=0;i<2;i++) {
        System *s=systems[i];
        HvCpu *c=&s->cpu;
        c->pc=VA(split_bytes);
        if (odd) {
            uint64_t *pt=(void *)(s->ram + PAGE*2);
            pt[NEXT/PAGE+3]=pt[NEXT/PAGE];
            pt[DATA/PAGE+3]=pt[DATA/PAGE];
            c->x[10]+=3*PAGE;
            uint64_t pa;
            bad |= !!hv_mmu_access(c,DATA+3*PAGE,HV_ACC_READ,0,&pa);
            if (layout < MISSING) bad |= !!hv_mmu_access(c,NEXT+3*PAGE,HV_ACC_READ,0,&pa);
        }
    }
    bad |= run_both();
    if (layout == FORWARD || layout == BACKWARD)
        bad |= !optimized.cpu.profile[1] || optimized.cpu.profile[2];
    if (bad && ++failed <= 8) printf("byte layout=%d edge=%u odd=%d\n",layout,edge,odd);
}

/* Exercise scaled index arithmetic with a non-unit step and a forward
   edge, a negative unscaled offset, pairs and a non-monotonic load order. */
static void scaled(enum Layout layout, unsigned edge) {
    tests++;
    int bad = prepare(&scalar, layout, edge, 0) || prepare(&optimized, layout, edge, 0);
    scalar.cpu.pc = optimized.cpu.pc = VA(split_scaled);
    bad |= run_both() || optimized.cpu.x[12] != 18 || optimized.cpu.pc != VA(split_done);
#ifdef HV_CPU_PROFILE
    for (unsigned i = 0; i < 3; ++i) hits[i] += optimized.cpu.profile[i];
    if (layout == LINEAR) bad |= !optimized.cpu.profile[0];
    else if (edge == 64 || edge == 512) bad |= !optimized.cpu.profile[1];
#endif
    if (bad && ++failed <= 8) printf("scaled layout=%d edge=%u\n", layout, edge);
}

static void check(enum Layout layout, unsigned edge, unsigned skip) {
    ++tests;
    int bad = prepare(&scalar, layout, edge, skip) ||
              prepare(&optimized, layout, edge, skip) || run_both();
    HvCpu *c = &optimized.cpu;
    if (layout >= MISSING && skip != 32) {
        /* The low rows are valid, the final 8-byte access either
           straddles the boundary or starts on the inaccessible page. */
        unsigned fsc = layout == MISSING ? HV_FSC_TRANSLATION(3) : HV_FSC_PERMISSION(3);
        bad |= c->pc != 0x400 || c->esr_el1 != (0x92000000u | fsc) ||
               c->elr_el1 != VA(split_wide) || c->far_el1 < NEXT;
    } else {
        bad |= c->pc != VA(split_done) || c->x[12] != 33 || c->esr_el1;
    }
#ifdef HV_CPU_PROFILE
    for (unsigned i = 0; i < 3; ++i) hits[i] += c->profile[i];
    if (layout >= MISSING)
        bad |= c->profile[0] || c->profile[1] || !c->profile[2];
#endif
    if (bad) {
        if (++failed <= 8)
            printf("split layout=%d edge=%u skip=%u pc=%lx ELR=%lx FAR=%lx ESR=%lx\n",
                   layout, edge, skip, (unsigned long)c->pc, (unsigned long)c->elr_el1,
                   (unsigned long)c->far_el1, (unsigned long)c->esr_el1);
    }
}

#ifdef HV_CPU_PROFILE
/* hv_run normally consumes pending requests before dispatch. Enter the
   already-warmed block directly, to deliver the request at the header
   poll after the compiler has borrowed registers. Check state at the
   exact resumption PC and after re-entering through the dispatcher. */
static void poll_check(enum Layout layout) {
    uint32_t *text = NULL;
    for (int i = 0; i < optimized.m.nblocks; ++i)
        if (optimized.m.blocks[i].va == CODE) text = optimized.m.blocks[i].code;
    if (!text || prepare(&scalar, layout, 640, 2) || prepare(&optimized, layout, 640, 2)) {
        failed++;
        return;
    }
    HvCpu *c = &optimized.cpu;
    c->exit_req = 1;
    hv_fp_enter(c);
    hv_enter(c, text);
    hv_fp_leave(c);
    c->exit_req = 0;
    if (!c->profile[layout == LINEAR ? 0 : 1] || mismatch() || run_both()) {
        printf("split interrupted state or resume failed, layout=%d\n", layout);
        failed++;
    }
    polls++;
}
#endif

int main(void) {
    if (init(&scalar, 1) || init(&optimized, 0)) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    for (unsigned edge=1;edge<=56;edge++)
        for (int layout=LINEAR;layout<=DENIED;layout++)
            for (int odd=0;odd<2;odd++) byte_case(layout,edge,odd);
    /* Sweep the exact boundary through and around every load cluster. */
    for (unsigned edge = 1; edge <= 1200; edge++) {
        if (edge > 52 && edge < 380 && edge % 37) continue;
        if (edge > 428 && edge < 1148 && edge % 37) continue;
        check(LINEAR, edge, 1);
        check(FORWARD, edge, 0);
        check(BACKWARD, edge, edge % 33);
    }
    for (unsigned skip = 0; skip <= 32; skip++) {
        for (int layout = MISSING; layout <= DENIED; ++layout) {
            check(layout, 640, skip);
            check(layout, 1153 + skip, skip);
            check(layout, 1157 + skip, skip);
        }
    }
    for (unsigned edge = 0; edge <= 912; edge += 8)
        for (int layout = LINEAR; layout <= BACKWARD; layout++) scaled(layout, edge);
#ifdef HV_CPU_PROFILE
    poll_check(LINEAR);
    poll_check(FORWARD);
    poll_check(BACKWARD);
    if (!hits[0] || !hits[1] || !hits[2]) failed++;
#endif
    printf("affine path entries contiguous=%llu split=%llu fallback=%llu\n",
           (unsigned long long)hits[0], (unsigned long long)hits[1], (unsigned long long)hits[2]);
    printf("%u split cases and %u interruption checks, %u failures\n", tests, polls, failed);
    hv_machine_free(&optimized.m);
    hv_machine_free(&scalar.m);
    return failed != 0;
}
