// SPDX-License-Identifier: GPL-2.0-or-later
/* EL0 dependent loads. A deterministic chain visits a page seam only on
   its last lap. A fault must leave the loaded index and remaining count
   from the last successful lap, even halfway through a native batch. */
#include "harness.h"
#include "mmu.h"

__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global chase_lsl,chase_uxtw,chase_ptr,chase_pair,chase_alias,chase_done\n"
    "chase_lsl: ldr w8,[x22,x8,lsl #2]\n"
    "subs w9,w9,#1\n"
    "b.ne chase_lsl\n"
    "b chase_done\n"
    "chase_uxtw: ldr w8,[x22,w8,uxtw #2]\n"
    "subs w9,w9,#1\n"
    "b.ne chase_uxtw\n"
    "b chase_done\n"
    "chase_ptr: ldr x8,[x8]\n"
    "sub x9,x9,#1\n"
    "cbnz x9,chase_ptr\n"
    "b chase_done\n"
    "chase_pair: ldp x6,x7,[x28],#16\n"
    "b chase_done\n"
    "chase_alias: ldr x28,[x28,x6,lsl #3]\n"
    "b chase_done\n"
    "chase_done: nop\n"
    ".popsection\n");

extern const char chase_lsl[], chase_uxtw[], chase_ptr[], chase_pair[], chase_alias[], chase_done[];
enum { PAGE=4096, CODE=0x10000, DATA=0x20000, SEAM=DATA+PAGE, PA=0x100000, VECTOR=0x400 };
enum Layout { MISSING, DENIED, LINEAR, FORWARD, BACKWARD };
#define PC(sym) (CODE + (uintptr_t)(sym) - (uintptr_t)chase_lsl)
#define DESC(page, ap) ((PA + PAGE * (page)) | 0x403u | ((ap) << 6))
#define INITIAL_FLAGS 0xb0000000u

typedef struct {
    HvMachine m;
    HvCpu cpu;
    _Alignas(16384) unsigned char ram[16 * PAGE];
} System;
static System scalar, compiled;
static unsigned tests, failed, faults;

static int init(System *s, int slow) {
    if (hv_machine_init(&s->m, 4 << 20) ||
        hv_machine_add_ram(&s->m, PA, sizeof s->ram, s->ram, 0)) return 1;
    s->m.slow_mem = slow;
    s->m.stop_pc = PC(chase_done);
    s->m.stop_pc2 = VECTOR;
    if (s->m.stop_pc + 4 > CODE + PAGE) return 1;
    memcpy(s->ram + 4*PAGE, chase_lsl, s->m.stop_pc + 4 - CODE);
    uint64_t *root = (void *)s->ram, *mid = (void *)(s->ram + PAGE);
    uint64_t *leaf = (void *)(s->ram + 2*PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2*PAGE) | 3;
    leaf[CODE/PAGE] = DESC(4,3);
    leaf[DATA/PAGE] = DESC(10,3);
    return 0;
}

/* Use byte copies so all unaligned and discontiguous cases are defined. */
static void write_link(System *s, unsigned frame, unsigned va, uint64_t link, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        unsigned page = va + i < SEAM ? 10 : frame;
        s->ram[page*PAGE + ((va+i) & (PAGE-1))] = (unsigned char)(link >> (8*i));
    }
}

static int execute(System *s, uint64_t pc, enum Layout map, unsigned prior,
                   unsigned room, int warm, unsigned bytes) {
    HvCpu *c = &s->cpu;
    hv_cpu_reset(c, &s->m);
    seed_cpu(c, 113 + prior, DATA + 512);
    c->pc = pc;
    c->el = c->spsel = 0;
    c->nzcv = INITIAL_FLAGS;
    c->cpacr_el1 = 3u << 20;
    c->ttbr0_el1 = PA;
    c->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    c->mair_el1 = 0xff;
    c->sctlr_el1 |= 1;
    unsigned frame = map == FORWARD ? 14 : map == BACKWARD ? 8 : 11;
    uint64_t *leaf = (void *)(s->ram + PAGE*2);
    leaf[SEAM/PAGE] = map == MISSING ? 0 : DESC(frame, map == DENIED ? 0 : 3);
    memset(s->ram + PAGE*8, 0xd7, 8*PAGE);
    unsigned last = SEAM - room;
    if (pc == PC(chase_pair) || pc == PC(chase_alias)) {
        c->x[6] = 3;
        c->x[28] = pc == PC(chase_pair) ? last : last - 24;
    } else {
        int ptr = pc == PC(chase_ptr);
        unsigned base = last - 960*4;
        c->x[22] = base;
        c->x[9] = prior + 1;
        for (unsigned i = 0; i <= prior; i++) {
            unsigned index = i == prior ? 960 : (i * 137 + 7) % 256;
            unsigned va = ptr ? (i == prior ? last : DATA + 8*index) : base + index*4;
            uint64_t link = ptr ? va : index;
            if (i == 0) {
                c->x[8] = link;
                if (pc == PC(chase_uxtw)) c->x[8] |= 0xabcdef0100000000ull;
            } else {
                unsigned prev = ((i-1)*137 + 7) % 256;
                write_link(s, frame, ptr ? DATA + 8*prev : base + 4*prev, link, bytes);
            }
        }
    }
    write_link(s, frame, last, 0xa4b5c6d789abcdefull, bytes > 8 ? 8 : bytes);
    if (bytes > 8) write_link(s, frame, last + 8, 0xb1c2d3e4f5061728ull, 8);
    uint64_t pa;
    if (warm && hv_mmu_access(c, DATA, HV_ACC_READ, 0, &pa)) return 1;
    if (warm && map >= LINEAR && hv_mmu_access(c, SEAM, HV_ACC_READ, 0, &pa)) return 1;
    return hv_run(c) != HV_EXIT_HALT;
}

static void check(uint64_t pc, enum Layout map, unsigned prior, unsigned room, int warm) {
    unsigned bytes = pc == PC(chase_pair) ? 16 : pc <= PC(chase_uxtw) ? 4 : 8;
    tests++;
    int bad = execute(&scalar, pc, map, prior, room, warm, bytes);
    bad |= execute(&compiled, pc, map, prior, room, warm, bytes);
    HvCpu *a = &scalar.cpu, *b = &compiled.cpu;
    bad |= compare_cpus("dependent read", a, b);
    bad |= a->x[18] != b->x[18] || a->pc != b->pc || a->el != b->el ||
           a->spsr_el1 != b->spsr_el1 || a->elr_el1 != b->elr_el1 ||
           a->esr_el1 != b->esr_el1 || a->far_el1 != b->far_el1 ||
           a->sp_el0 != b->sp_el0 || a->spsel != b->spsel ||
           memcmp(scalar.ram + 8*PAGE, compiled.ram + 8*PAGE, 8*PAGE);
    if (map < LINEAR && room < bytes) {
        faults++;
        uint32_t esr = 0x92000000u | (map == DENIED ? HV_FSC_PERMISSION(3) : HV_FSC_TRANSLATION(3));
        uint32_t flags = prior && bytes == 4 ? 0x20000000u : INITIAL_FLAGS;
        bad |= b->pc != VECTOR || b->elr_el1 != pc || b->far_el1 != SEAM ||
               b->esr_el1 != esr || (b->spsr_el1 & 0xf0000000u) != flags;
        if (pc <= PC(chase_ptr)) {
            uint64_t index = bytes == 4 ? 960 : SEAM - room;
            if (!prior && pc == PC(chase_uxtw)) index |= 0xabcdef0100000000ull;
            bad |= b->x[8] != index || b->x[9] != 1;
        }
    } else {
        bad |= b->pc != PC(chase_done) || b->esr_el1 != 0;
        if (pc <= PC(chase_ptr)) {
            uint64_t expected = bytes == 4 ? 0x89abcdefu : 0xa4b5c6d789abcdefull;
            bad |= b->x[8] != expected || b->x[9] ||
                   (b->nzcv & 0xf0000000u) != (bytes == 4 ? 0x60000000u : INITIAL_FLAGS);
        }
    }
    if (bad && ++failed <= 8)
        printf("dependent pc=%lx map=%d prior=%u room=%u warm=%d FAR=%lx ESR=%lx\n",
               (unsigned long)pc, map, prior, room, warm,
               (unsigned long)b->far_el1, (unsigned long)b->esr_el1);
}

int main(void) {
    if (init(&scalar, 1) || init(&compiled, 0)) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    for (int map = MISSING; map <= BACKWARD; map++) {
        for (unsigned i = 0; i <= 17; i++) {
            for (unsigned room = 0; room <= 4; room++) {
                check(PC(chase_lsl), map, i, room, 1);
                check(PC(chase_uxtw), map, i, room, 1);
            }
            check(PC(chase_ptr), map, i, i % 9, 1);
            check(PC(chase_lsl), map, i, 0, 0);
            check(PC(chase_uxtw), map, i, 4, 0);
        }
        for (unsigned room = 0; room <= 16; room++) {
            check(PC(chase_pair), map, 0, room, room & 1);
            if (room <= 8) check(PC(chase_alias), map, 0, room, room & 1);
        }
    }
    printf("%u dependent and dense read checks, %u faults, %u failures\n", tests, faults, failed);
    hv_machine_free(&compiled.m);
    hv_machine_free(&scalar.m);
    return failed != 0;
}
