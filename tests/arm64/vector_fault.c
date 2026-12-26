// SPDX-License-Identifier: GPL-2.0-or-later
/* Differential EL0 checks for page-batched vector transfers. Keep the code
   mapped while changing both source and destination frames between trials.
   The reference always handles each memory instruction in the C helper. */
#include "harness.h"
#include "mmu.h"

__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global vf_pair,vf_reverse,vf_post,vf_struct,vf_lane,vf_done\n"
    "vf_pair:\n"
    "prfm pldl1keep,[x0,#256]\n"
    "ldp q0,q1,[x0]\n"
    "ldp q2,q3,[x0,#32]\n"
    "stp q0,q1,[x1]\n"
    "subs x2,x2,#128\n"
    "ldp q4,q5,[x0,#64]\n"
    "ldp q6,q7,[x0,#96]\n"
    "add x0,x0,#128\n"
    "prfm pstl1keep,[x1,#512]\n"
    "stp q2,q3,[x1,#32]\n"
    "stp q4,q5,[x1,#64]\n"
    "stp q6,q7,[x1,#96]\n"
    "add x1,x1,#128\n"
    "b.hs vf_pair\n"
    "b vf_done\n"
    "vf_reverse:\n"
    "sub x0,x0,#64\n"
    "sub x1,x1,#64\n"
    "prfum pldl1keep,[x0,#-128]\n"
    "ldp q22,q23,[x0,#32]\n"
    "ldp q20,q21,[x0]\n"
    "stp q20,q21,[x1]\n"
    "stp q22,q23,[x1,#32]\n"
    "subs w2,w2,#64\n"
    "b.hi vf_reverse\n"
    "b vf_done\n"
    "vf_post:\n"
    "ld1 {v4.16b,v5.16b,v6.16b,v7.16b},[x0],#64\n"
    "prfm pldl1keep,[x0,#256]\n"
    "st1 {v4.16b,v5.16b,v6.16b,v7.16b},[x1],#64\n"
    "subs x2,x2,#64\n"
    "b.hs vf_post\n"
    "b vf_done\n"
    "vf_struct:\n"
    "ld3 {v24.16b,v25.16b,v26.16b},[x0],#48\n"
    "st3 {v24.16b,v25.16b,v26.16b},[x1],#48\n"
    "subs w2,w2,#1\n"
    "b.ne vf_struct\n"
    "b vf_done\n"
    "vf_lane:\n"
    "ld1 {v7.s}[3],[x0],#4\n"
    "st1 {v7.s}[3],[x1],#4\n"
    "subs w2,w2,#1\n"
    "b.ne vf_lane\n"
    "b vf_done\n"
    "vf_done: nop\n"
    ".popsection\n");

extern const char vf_pair[], vf_reverse[], vf_post[], vf_struct[], vf_lane[], vf_done[];
enum { PAGE = 4096, PA = 0x100000, CODE = 0x10000, SRC = 0x21000, DST = 0x25000,
       VECTOR = 0x400, LAPS = 7 };
#define PC(p) (CODE + (uintptr_t)(p) - (uintptr_t)vf_pair)
#define DESC(frame,ap) ((PA + PAGE*(frame)) | 0x403u | ((ap) << 6))
enum Layout { LINEAR, SHUFFLED, MISSING, DENIED };

typedef struct {
    HvMachine machine;
    HvCpu cpu;
    _Alignas(16384) unsigned char ram[PAGE*16];
} Guest;
static Guest reference, candidate;
static unsigned failures, trials, polls;

typedef struct {
    const char *code;
    unsigned stride, count, stop;
} Shape;
static const Shape shapes[] = {
    {vf_pair, 128, (LAPS-1)*128+7, 5},
    {vf_reverse, 64, LAPS*64, 6},
    {vf_post, 64, (LAPS-1)*64, 2},
    {vf_struct, 48, LAPS, 1},
    {vf_lane, 4, LAPS, 1}
};

static int init(Guest *g, int slow) {
    HvMachine *m = &g->machine;
    if (hv_machine_init(m, 4 << 20) || hv_machine_add_ram(m, PA, sizeof g->ram, g->ram, 0)) return 1;
    m->slow_mem = slow;
    m->stop_pc = PC(vf_done);
    m->stop_pc2 = VECTOR;
    if (m->stop_pc + 4 > CODE + PAGE) return 1;
    memcpy(g->ram + 4*PAGE, vf_pair, m->stop_pc + 4 - CODE);
    uint64_t *root = (void *)g->ram, *mid = (void *)(g->ram + PAGE), *leaf = (void *)(g->ram + 2*PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2*PAGE) | 3;
    leaf[CODE/PAGE] = DESC(4,3);
    return 0;
}

static int prepare(Guest *g, const Shape *s, int write, unsigned room, enum Layout layout, int warm) {
    HvCpu *c = &g->cpu;
    hv_cpu_reset(c, &g->machine);
    seed_cpu(c, 173, DST - 128);
    c->pc = PC(s->code);
    c->el = c->spsel = 0;
    c->nzcv = 0xb0000000;
    c->cpacr_el1 = 3u << 20;
    c->ttbr0_el1 = PA;
    c->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    c->mair_el1 = 0xff;
    c->sctlr_el1 |= 1;
    c->x[2] = s->count;
    for (unsigned i = 8*PAGE; i < sizeof g->ram; i++)
        g->ram[i] = (i*43 ^ (i >> 6) ^ ((i/PAGE)*13)) & 255;
    uint64_t *leaf = (void *)(g->ram + 2*PAGE);
    int reverse = s->code == vf_reverse;
    for (int dest = 0; dest < 2; dest++) {
        unsigned seam = dest ? DST : SRC;
        unsigned distance = (write == dest) ? room : 1539;
        c->x[dest] = reverse ? seam + distance : seam - distance;
        for (unsigned side = 0; side <= 1; side++) {
            unsigned frame = dest ? 14 : 8;
            if (side) frame = layout == LINEAR ? frame + 1 : dest ? 10 : 12;
            int boundary = (dest == write && side != (unsigned)reverse);
            int denied = boundary && layout == DENIED;
            int missing = boundary && layout == MISSING;
            unsigned va = seam - PAGE + side*PAGE;
            /* Read-only source and optionally read-only destination. */
            unsigned ap = denied ? (dest ? 3 : 0) : dest ? 1 : 3;
            leaf[va/PAGE] = missing ? 0 : DESC(frame,ap);
            if (warm && !missing && (!denied || dest)) {
                uint64_t pa;
                if (hv_mmu_access(c, va, dest && !denied ? HV_ACC_WRITE : HV_ACC_READ, 0, &pa))
                    return 1;
            }
        }
    }
    return 0;
}

static int mismatch(void) {
    HvCpu *a = &reference.cpu, *b = &candidate.cpu;
    return compare_cpus("vector stream", a, b) || a->x[18] != b->x[18] ||
           a->sp_el0 != b->sp_el0 || a->spsr_el1 != b->spsr_el1 || a->el != b->el ||
           a->pc != b->pc || a->elr_el1 != b->elr_el1 || a->far_el1 != b->far_el1 ||
           a->esr_el1 != b->esr_el1 ||
           memcmp(reference.ram + 8*PAGE, candidate.ram + 8*PAGE, 8*PAGE);
}

/* Inject a request on an already translated body. A bounded prefix can
   commit before the poll. Check its guest addresses, resume and compare. */
static int interrupt(const Shape *s) {
    HvMachine *m = &candidate.machine;
    HvCpu *c = &candidate.cpu;
    uint32_t *text = NULL;
    for (int i = 0; i < m->nblocks; i++)
        if (m->blocks[i].va == c->pc) text = m->blocks[i].code;
    if (!text) return 1;
    uint64_t src = c->x[0], dst = c->x[1];
    c->exit_req = 1;
    hv_fp_enter(c);
    hv_enter(c,text);
    hv_fp_leave(c);
    c->exit_req = 0;
    uint64_t moved = s->code == vf_reverse ? src - c->x[0] : c->x[0] - src;
    /* Ordinary translation can poll immediately before the original latch.
       A batched transfer instead resumes on the next iteration's header. */
    uint64_t latch = PC(s->code) + (s->code == vf_pair ? 52 : s->code == vf_reverse ? 32 : 16);
    polls++;
    return (c->pc != PC(s->code) && !(c->pc == latch && moved == s->stride)) ||
           moved > 2*s->stride || moved % s->stride || c->x[2] != s->count - moved ||
           (c->nzcv & 0xf0000000u) != (moved ? 0x20000000u : 0xb0000000u) ||
           c->x[0] - src != c->x[1] - dst;
}

static void check(const Shape *s, int write, unsigned room, enum Layout layout, int warm, int stop, int poll) {
    trials++;
    if (stop) {
        hv_flush_blocks(&reference.machine);
        hv_flush_blocks(&candidate.machine);
        reference.machine.stop_pc = candidate.machine.stop_pc = PC(s->code) + 4*s->stop;
    }
    int bad = prepare(&reference,s,write,room,layout,warm) ||
              prepare(&candidate,s,write,room,layout,warm);
    if (!bad && poll) bad = interrupt(s);
    bad |= hv_run(&reference.cpu) != HV_EXIT_HALT;
    bad |= hv_run(&candidate.cpu) != HV_EXIT_HALT;
    bad |= mismatch();
    HvCpu *c = &candidate.cpu;
    unsigned total = LAPS*s->stride;
    if (!stop && layout >= MISSING && room < total) {
        unsigned fsc = layout == MISSING ? HV_FSC_TRANSLATION(3) : HV_FSC_PERMISSION(3);
        unsigned seam = write ? DST : SRC;
        bad |= c->pc != VECTOR || c->esr_el1 != (0x92000000u | (write << 6) | fsc);
        bad |= c->far_el1 < seam - PAGE || c->far_el1 >= seam + PAGE;
        bad |= c->elr_el1 < PC(s->code) || c->elr_el1 >= PC(vf_done);
    } else {
        bad |= c->pc != candidate.machine.stop_pc || c->esr_el1;
        if (!stop) {
            int reverse = s->code == vf_reverse;
            int delta = reverse ? -(int)total : (int)total;
            bad |= c->x[0] != (uint64_t)(SRC + delta + (reverse ? 1 : -1)*(int)(write ? 1539 : room));
            bad |= c->x[1] != (uint64_t)(DST + delta + (reverse ? 1 : -1)*(int)(write ? room : 1539));
        }
    }
    if (bad && ++failures <= 8)
        printf("vector entry=%lx write=%d room=%u map=%d warm=%d stop=%d poll=%d pc=%lx elr=%lx far=%lx esr=%lx\n",
               (unsigned long)PC(s->code), write, room, layout, warm, stop, poll,
               (unsigned long)c->pc, (unsigned long)c->elr_el1, (unsigned long)c->far_el1, (unsigned long)c->esr_el1);
    if (stop) {
        reference.machine.stop_pc = candidate.machine.stop_pc = PC(vf_done);
        hv_flush_blocks(&reference.machine);
        hv_flush_blocks(&candidate.machine);
    }
}

int main(void) {
    if (init(&reference,1) || init(&candidate,0)) return 1;
    hv_knob[HV_K_GROUPS] = 0;
    for (unsigned i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        const Shape *s = &shapes[i];
        unsigned n = s->stride;
        unsigned edge[] = {0,1,n-1,n,n+1,2*n,3*n-1,3*n+1,6*n,7*n-1,7*n};
        for (int map = LINEAR; map <= DENIED; map++)
            for (int write = 0; write < 2; write++)
                for (unsigned j = 0; j < sizeof edge / sizeof edge[0]; j++)
                    check(s,write,edge[j],map,j&1,0,0);
        if (i < 3) check(s,1,2*n,SHUFFLED,1,0,1);
        check(s,1,2*n,SHUFFLED,1,1,0);
    }
    printf("%u vector transfer cases including %u interruptions, %u failures\n",trials,polls,failures);
    hv_machine_free(&reference.machine);
    hv_machine_free(&candidate.machine);
    return failures != 0;
}
