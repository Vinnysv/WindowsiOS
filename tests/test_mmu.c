// Stage 1 walker: granules, block sizes, TTBR0/TTBR1, TBI, permissions and
// fault codes, checked against hv_mmu_walk and translated EL0 loads.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "dispatch.h"
#include "mmu.h"
#include "sysreg.h"

#define PT_PA 0x80000000ull
#define PT_SIZE (1u << 20)

static uint8_t *pt;
static uint64_t pt_next;
static int failures, checks;

static uint64_t *host(uint64_t pa) {
    return (uint64_t *)(pt + (pa - PT_PA));
}

static uint64_t alloc_table(void) {
    uint64_t pa = PT_PA + pt_next;
    pt_next += 65536; /* big enough and aligned for any granule */
    memset(host(pa), 0, 65536);
    return pa;
}

/* Install a leaf for va at `leaf_level`, creating tables from the start level. */
static uint64_t *map(uint64_t root, int g, int inputsize, uint64_t va, int leaf_level, uint64_t desc,
                     uint64_t table_bits) {
    int stride = g - 3;
    int levels = (inputsize - g + stride - 1) / stride;
    uint64_t table = root;
    for (int level = 4 - levels;; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t *e = &host(table)[(va >> shift) & ((1ull << idx_bits) - 1)];
        if (level == leaf_level) {
            *e = desc;
            return e;
        }
        if (!(*e & 1)) *e = alloc_table() | 3 | table_bits;
        table = *e & 0x0000fffffffff000ull & ~((1ull << g) - 1);
    }
}

#define AF (1ull << 10)
#define PAGE 3ull
#define BLOCK 1ull
#define AP(x) ((uint64_t)(x) << 6)
#define PXN (1ull << 53)
#define UXN (1ull << 54)

static void expect(const char *what, HvCpu *cpu, uint64_t va, HvAccess acc, int el, uint64_t want_pa, uint32_t want_fsc) {
    HvWalk w;
    hv_mmu_walk(cpu, va, acc, el, &w);
    checks++;
    if (w.fsc != want_fsc || (!want_fsc && w.pa != want_pa)) {
        printf("  FAIL %s: va %llx -> pa %llx fsc %02x, expected pa %llx fsc %02x\n", what, (unsigned long long)va,
               (unsigned long long)w.pa, w.fsc, (unsigned long long)want_pa, want_fsc);
        failures++;
    }
}

/* Run the same translated instruction throughout. A correct walker alone
   cannot detect a stale read tag/addend still in use by generated code. */
#define LOAD_PC 0x41000ull
static void check_load(HvCpu *cpu, const char *what, uint64_t va, uint64_t want, uint32_t fsc) {
    const uint64_t untouched = 0xababababababababull;
    cpu->el = 0;
    cpu->spsel = 0;
    cpu->pc = LOAD_PC;
    cpu->x[2] = va;
    cpu->x[3] = untouched;
    cpu->esr_el1 = cpu->far_el1 = cpu->elr_el1 = 0;
    int result = hv_run_one(cpu);
    int ok = result == HV_EXIT_BRANCH && cpu->x[2] == va;
    if (fsc) {
        ok &= cpu->el == 1 && cpu->exit_reason == HV_EXIT_EXCEPTION &&
              cpu->elr_el1 == LOAD_PC && cpu->far_el1 == va &&
              cpu->esr_el1 == (0x92000000u | fsc) && cpu->x[3] == untouched;
    } else {
        ok &= cpu->el == 0 && cpu->pc == LOAD_PC + 4 && cpu->x[3] == want;
    }
#ifdef HV_DENSE_READ_LAYOUT
    if (hv_dense_reads()) {
        uint32_t slot = (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
        HvTlbEntry *ent = hv_tlb_ent(cpu, slot, 0);
        ok &= cpu->tlb_read[slot].read_tag == ent->read_tag &&
              (ent->read_tag == HV_TLB_INVALID || cpu->tlb_read[slot].addend == ent->addend);
    }
#endif
    checks++;
    if (!ok) {
        printf("  FAIL EL0 %s: VA %llx exit %d PC %llx x3 %llx expected %llx ESR %llx expected FSC %x FAR %llx ELR %llx\n",
               what, (unsigned long long)va, result, (unsigned long long)cpu->pc, (unsigned long long)cpu->x[3],
               (unsigned long long)(fsc ? untouched : want), (unsigned long long)cpu->esr_el1, fsc,
               (unsigned long long)cpu->far_el1, (unsigned long long)cpu->elr_el1);
        failures++;
    }
}

/* Windows performs the TTBR0 change under a transient ASID 0 in TTBR1. */
static void switch_process(HvCpu *cpu, uint64_t root, uint64_t asid) {
    cpu->el = cpu->spsel = 1;
    cpu->x[0] = 0;
    hv_sysreg_msr(cpu, 0xd5182020u, 0);
    cpu->x[0] = root;
    hv_sysreg_msr(cpu, 0xd5182000u, 0);
    cpu->x[0] = asid << 48;
    hv_sysreg_msr(cpu, 0xd5182020u, 0);
}

static void translated_loads(HvMachine *m, HvCpu *cpu) {
    hv_cpu_reset(cpu, m);
    pt_next = 0;
    const uint64_t va = 0x62000, alias = va + ((uint64_t)HV_TLB_SIZE << HV_TLB_PAGE_BITS);
    const uint64_t code = PT_PA + 0xc0000, a = PT_PA + 0xd0000, b = PT_PA + 0xe0000;
    const uint64_t ro = PAGE | AF | AP(3), data = ro | UXN;
    const uint64_t root_a = alloc_table(), root_b = alloc_table();
    map(root_a, 12, 39, LOAD_PC, 3, code | ro, 0);
    map(root_b, 12, 39, LOAD_PC, 3, code | ro, 0);
    uint64_t *pte = map(root_a, 12, 39, va, 3, a | data, 0);
    map(root_a, 12, 39, va + 4096, 3, b | data, 0);
    map(root_a, 12, 39, alias, 3, b | data, 0);
    map(root_b, 12, 39, va, 3, b | data, 0);
    *host(code) = 0xf9400043u; /* ldr x3,[x2] */
    *host(a) = 0x56789abcdef01234ull;
    *host(b) = 0xfedcba9876543210ull;
    *host(a + 4088) = 0xdecafbad12345678ull;
    m->stop_pc = LOAD_PC + 4;
    m->stop_pc2 = 0x400; /* lower EL synchronous exception vector */
    cpu->tcr_el1 = 25 | (1ull << 22) | (1ull << 23) | (5ull << 32) | (1ull << 36);
    cpu->mair_el1 = 0xff;
    cpu->sctlr_el1 |= 1;
    switch_process(cpu, root_a, 11);
    for (int i = 0; i < 16; i++) {
        check_load(cpu, "A refill", va, *host(a), 0);
        check_load(cpu, "A hit", va, *host(a), 0);
        check_load(cpu, "collision", alias, *host(b), 0);
        check_load(cpu, "alias hit", alias, *host(b), 0);
    }
    check_load(cpu, "last eight bytes", va + 4088, *host(a + 4088), 0);
    check_load(cpu, "split over nonadjacent RAM", va + 4092, (*host(b) << 32) | (*host(a + 4088) >> 32), 0);
    for (int i = 0; i < 8; i++) {
        switch_process(cpu, root_b, 22);
        check_load(cpu, "B same VA", va, *host(b), 0);
        switch_process(cpu, root_a, 11);
        check_load(cpu, "A restored", va, *host(a), 0);
    }
    *pte = b | data;
    hv_tlb_flush_va_asid(cpu, va, 11);
    check_load(cpu, "local remap", va, *host(b), 0);
    *pte = a | data;
    hv_tlb_flush_user_range(cpu, va - 4096, 8192);
    check_load(cpu, "range remap", va, *host(a), 0);
    *pte = b | data;
    checks++;
    if (hv_tlbi_drop_remote_va(cpu, va, 11) != 1) {
        printf("  FAIL remote invalidation of a quiescent 4K mapping\n");
        failures++;
    }
    check_load(cpu, "remote remap", va, *host(b), 0);
    *pte = b | PAGE | AF | AP(0) | UXN;
    hv_tlb_flush_user(cpu);
    check_load(cpu, "permission revoked", va, 0, HV_FSC_PERMISSION(3));
    *pte = a | data;
    hv_tlb_flush(cpu);
    check_load(cpu, "permission restored", va, *host(a), 0);
    /* Overflow the per-process fill log to force the full table scan. */
    uint64_t pa;
    for (unsigned i = 0; i <= HV_USER_FILLS; i++)
        hv_mmu_access(cpu, va, HV_ACC_READ, 0, &pa);
    *pte = b | data;
    hv_tlb_flush_user(cpu);
    check_load(cpu, "overflow remap", va, *host(b), 0);
    *pte = 0;
    hv_tlb_flush_va(cpu, va);
    check_load(cpu, "unmapped", va, 0, HV_FSC_TRANSLATION(3));

    /* A TLBI of a different 4K slot in the same 2M mapping must evict
       the cached subpage as well. */
    const uint64_t large = 0x20000000;
    uint64_t *block = map(root_a, 12, 39, large, 2, PT_PA | BLOCK | AF | AP(3) | UXN, 0);
    check_load(cpu, "large block", large + (a - PT_PA), *host(a), 0);
    *block = 0;
    hv_tlb_flush_va_asid(cpu, large, 11);
    check_load(cpu, "large block revoked", large + (a - PT_PA), 0, HV_FSC_TRANSLATION(2));
}

/* Windows writes TTBR1 at every process switch while nearly all of its kernel is
   mapped global. Global pages must stay in the TLB, and non-global ones, data and
   code, must never leak from one TTBR1 to another. */
#define KGLOBAL 0xffffffc000041000ull
#define KLOCAL  0xffffffc000042000ull
#define KDATA   0xffffffc000043000ull
#define KSHARED 0xffffffc000044000ull
#define NG (1ull << 11)
static void set_ttbr1(HvCpu *cpu, uint64_t root, uint64_t asid) {
    cpu->el = cpu->spsel = 1;
    cpu->x[0] = asid << 48 | root;
    hv_sysreg_msr(cpu, 0xd5182020u, 0);
}
static void check_kernel(HvCpu *cpu, const char *what, uint64_t target, uint64_t code, uint64_t local, uint64_t shared) {
    const unsigned loops = 24;
    cpu->el = cpu->spsel = 1;
    cpu->pc = KGLOBAL;
    cpu->x[0] = cpu->x[3] = cpu->x[4] = 0;
    cpu->x[1] = loops;
    cpu->x[2] = KDATA;
    cpu->x[5] = KSHARED;
    cpu->x[10] = target;
    int result = hv_run(cpu);
    checks++;
    if (result != HV_EXIT_HALT || cpu->pc != KGLOBAL + 24 || cpu->x[0] != code * loops || cpu->x[3] != local || cpu->x[4] != shared) {
        printf("  FAIL kernel %s: exit %d pc %llx code %llu data %llx shared %llx\n", what, result, (unsigned long long)cpu->pc,
               (unsigned long long)cpu->x[0] / loops, (unsigned long long)cpu->x[3], (unsigned long long)cpu->x[4]);
        failures++;
    }
}
static int kernel_cached(HvCpu *cpu, uint64_t va) {
    HvTlbEntry *e = hv_tlb_ent(cpu, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
    return e->read_tag == va - HV_TLB_ADJ;
}
static void want(const char *what, int got, int expected) {
    checks++;
    if (got != expected) {
        printf("  FAIL %s: %d, expected %d\n", what, got, expected);
        failures++;
    }
}

#ifndef REFERENCE_ENGINE /* those drop all kernel translations */
static void kernel_switches(HvMachine *m, HvCpu *cpu) {
    hv_cpu_reset(cpu, m);
    pt_next = 0;
    enum { N = 3 };
    const uint64_t text = PT_PA + 0xb0000, shared = PT_PA + 0xb1000, moved = PT_PA + 0xb2000, common = PT_PA + 0xb3000;
    uint64_t root[N], own[N], data[N], *shared_pte[N];
    const uint64_t code = PAGE | AF | AP(2), rw = PAGE | AF | AP(0) | PXN | UXN;
    for (int i = 0; i < N; i++) {
        root[i] = alloc_table();
        own[i] = PT_PA + 0xb4000 + (uint64_t)i * 4096;
        data[i] = PT_PA + 0xb8000 + (uint64_t)i * 4096;
        map(root[i], 12, 39, KGLOBAL, 3, text | code, 0);
        map(root[i], 12, 39, KGLOBAL + 0x8000, 3, common | code, 0);
        map(root[i], 12, 39, KLOCAL, 3, own[i] | code | NG, 0);
        map(root[i], 12, 39, KDATA, 3, data[i] | rw | NG, 0);
        shared_pte[i] = map(root[i], 12, 39, KSHARED, 3, shared | rw, 0);
        uint32_t *c = (uint32_t *)host(own[i]);
        c[0] = 0x91000000u | (uint32_t)(i + 1) << 10; /* add x0,x0,#i+1 */
        c[1] = 0xd65f03c0u;                           /* ret */
        *host(data[i]) = 0x1000 + (uint64_t)i;
    }
    static const uint32_t loop[] = {
        0xd63f0140, /* blr x10 */
        0xf9400043, /* ldr x3,[x2] */
        0xf94000a4, /* ldr x4,[x5] */
        0xf1000421, /* subs x1,x1,#1 */
        0x54ffff81, /* b.ne loop */
        0xd503201f, /* nop */
    };
    memcpy(host(text), loop, sizeof loop);
    uint32_t *c = (uint32_t *)host(common);
    c[0] = 0x91001c00u; /* add x0,x0,#7 */
    c[1] = 0xd65f03c0u;
    *host(shared) = 0x5555;
    *host(moved) = 0x6666;
    m->stop_pc = KGLOBAL + 24;
    m->stop_pc2 = 0x400;
    cpu->tcr_el1 = 25 | 25u << 16 | 2u << 30 | (1ull << 22) | (1ull << 7) | (5ull << 32) | (1ull << 36);
    cpu->mair_el1 = 0xff;
    cpu->sctlr_el1 |= 1;
    set_ttbr1(cpu, root[0], 1);
    hv_tlb_flush(cpu);

    /* Only global code so far: one set of branch targets serves every process. */
    for (int i = 0; i < 9; i++) {
        int p = i % N;
        set_ttbr1(cpu, root[p], (uint64_t)p + 1);
        want("non-global page dropped at a switch", kernel_cached(cpu, KDATA), 0);
        if (i) want("global page kept at a switch", kernel_cached(cpu, KSHARED), 1);
        check_kernel(cpu, "global code", KGLOBAL + 0x8000, 7, *host(data[p]), *host(shared));
    }
    want("global kernel code only", cpu->kernel_code_ng, 0);
    want("one salt for global code", (int)(cpu->ijc_salt[1] >> 48 == cpu->kernel_gen), 1);

    /* Each process's own code at one address, after targets were shared: 0 fills
       it under the shared salt, and 1 and 2 must not find 0's. */
    for (int i = 0; i < 12; i++) {
        int p = (i * i + i / 3) % N;
        set_ttbr1(cpu, root[p], (uint64_t)p + 1);
        check_kernel(cpu, "own code", KLOCAL, (uint64_t)p + 1, *host(data[p]), *host(shared));
        check_kernel(cpu, "common code", KGLOBAL + 0x8000, 7, *host(data[p]), *host(shared));
    }
    want("non-global kernel code seen", cpu->kernel_code_ng, 2);

    /* A global page changes only at a TLBI, here and from another CPU. */
    for (int i = 0; i < N; i++) *shared_pte[i] = moved | rw;
    hv_tlb_flush_va(cpu, KSHARED);
    check_kernel(cpu, "global remap", KGLOBAL + 0x8000, 7, *host(data[(cpu->ttbr1_el1 >> 48) - 1]), *host(moved));
    for (int i = 0; i < N; i++) *shared_pte[i] = shared | rw;
    want("remote TLBI of a global page", hv_tlbi_drop_remote_va(cpu, KSHARED, -1), 1);
    set_ttbr1(cpu, root[0], 1);
    check_kernel(cpu, "global remap by another CPU", KGLOBAL + 0x8000, 7, *host(data[0]), *host(shared));

    /* TLBI ASIDE1 takes the non-global pages and leaves the global ones. */
    cpu->el = 1;
    cpu->x[1] = 9ull << 48;
    hv_sysreg_sys(cpu, 0xd5088341u, 0); /* tlbi aside1is, x1 */
    want("global page after TLBI by ASID", kernel_cached(cpu, KSHARED), 1);
    want("non-global page after TLBI by ASID", kernel_cached(cpu, KDATA), 0);

    /* More non-global pages than the log holds: the scan may drop more, never less. */
    uint64_t pa;
    for (unsigned i = 0; i <= HV_KERNEL_FILLS; i++) hv_mmu_access(cpu, KDATA, HV_ACC_READ, 1, &pa);
    set_ttbr1(cpu, root[1], 2);
    want("non-global page after a full log", kernel_cached(cpu, KDATA), 0);
    check_kernel(cpu, "after a full log", KLOCAL, 2, *host(data[1]), *host(shared));
}
#endif

int main(void) {
    static HvMachine m;
    static HvCpu cpu;
    hv_machine_init(&m, 1 << 20);
    pt = aligned_alloc(65536, PT_SIZE);
    hv_machine_add_ram(&m, PT_PA, PT_SIZE, pt, 0);
    hv_cpu_reset(&cpu, &m);

    expect("mmu off", &cpu, 0x12345678, HV_ACC_WRITE, 1, 0x12345678, 0);

    /* 16 KB granule, 48-bit TTBR0 (four levels), 39-bit TTBR1 (three levels). */
    uint64_t r0 = alloc_table(), r1 = alloc_table();
    cpu.ttbr0_el1 = r0 | 0x1234ull << 48; /* an ASID must not leak into the table address */
    cpu.ttbr1_el1 = r1;
    cpu.mair_el1 = 0x00ff;
    cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37; /* T0SZ 16, TG0 16K, T1SZ 25, TG1 16K, TBI0 */
    cpu.sctlr_el1 |= 1;

    map(r0, 14, 48, 0x100004000, 3, 0x40008000 | PAGE | AF | AP(0), 0);
    expect("16K page", &cpu, 0x100004abc, HV_ACC_READ, 1, 0x40008abc, 0);
    expect("16K page, next page unmapped", &cpu, 0x100008000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(3));
    expect("16K, no level 1 table", &cpu, 0x7f0000000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(1));
    expect("16K, VA above T0SZ", &cpu, 0x0001000000000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    expect("TBI0 ignores the top byte", &cpu, 0x5a00000100004010, HV_ACC_READ, 1, 0x40008010, 0);
    cpu.tcr_el1 &= ~(1ull << 37);
    expect("without TBI0 a tag faults", &cpu, 0x5a00000100004010, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 |= 1ull << 37;

    map(r0, 14, 48, 0x200000000, 2, 0x82000000 | BLOCK | AF, 0);
    expect("16K: 32 MB block", &cpu, 0x201234560, HV_ACC_WRITE, 1, 0x83234560, 0);
    map(r0, 14, 48, 0x300000000, 3, 0x40010000 | PAGE, 0);
    expect("access flag clear", &cpu, 0x300000000, HV_ACC_READ, 1, 0, HV_FSC_ACCESS(3));

    /* Permissions. */
    map(r0, 14, 48, 0x100010000, 3, 0x40010000 | PAGE | AF | AP(2), 0); /* EL1 RO */
    expect("EL1 RO: read", &cpu, 0x100010000, HV_ACC_READ, 1, 0x40010000, 0);
    expect("EL1 RO: write", &cpu, 0x100010000, HV_ACC_WRITE, 1, 0, HV_FSC_PERMISSION(3));
    expect("EL1 only: EL0 read", &cpu, 0x100004000, HV_ACC_READ, 0, 0, HV_FSC_PERMISSION(3));
    map(r0, 14, 48, 0x100014000, 3, 0x40014000 | PAGE | AF | AP(1), 0); /* EL0 and EL1 RW */
    expect("EL0 RW: EL0 write", &cpu, 0x100014000, HV_ACC_WRITE, 0, 0x40014000, 0);
    expect("EL0 RW: EL1 cannot execute", &cpu, 0x100014000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    expect("EL0 RW: EL0 executes", &cpu, 0x100014000, HV_ACC_EXEC, 0, 0x40014000, 0);
    cpu.pstate_extra |= HV_PSTATE_PAN;
    expect("PAN: EL1 read of an EL0 page", &cpu, 0x100014000, HV_ACC_READ, 1, 0, HV_FSC_PERMISSION(3));
    expect("PAN: EL1 page unaffected", &cpu, 0x100004000, HV_ACC_READ, 1, 0x40008000, 0);
    expect("PAN: LDTR uses EL0 rights", &cpu, 0x100014000, HV_ACC_READ, 0, 0x40014000, 0);
    cpu.pstate_extra &= ~(uint64_t)HV_PSTATE_PAN;
    map(r0, 14, 48, 0x100018000, 3, 0x40018000 | PAGE | AF | AP(3) | UXN, 0); /* RO both, EL0 XN */
    expect("UXN: EL0 exec", &cpu, 0x100018000, HV_ACC_EXEC, 0, 0, HV_FSC_PERMISSION(3));
    expect("UXN: EL1 exec", &cpu, 0x100018000, HV_ACC_EXEC, 1, 0x40018000, 0);
    map(r0, 14, 48, 0x10001c000, 3, 0x4001c000 | PAGE | AF | PXN, 0);
    expect("PXN: EL1 exec", &cpu, 0x10001c000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    cpu.sctlr_el1 |= 1u << 19;
    expect("WXN: writable is not executable", &cpu, 0x100004000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    cpu.sctlr_el1 &= ~(1ull << 19);
    expect("no WXN: executable", &cpu, 0x100004000, HV_ACC_EXEC, 1, 0x40008000, 0);

    /* APTable on a new level 1 table: bit 61 = no EL0, bit 62 = no writes. */
    map(r0, 14, 48, 0x500000000000, 3, 0x40020000 | PAGE | AF | AP(1), 1ull << 61);
    expect("APTable no-EL0", &cpu, 0x500000000000, HV_ACC_READ, 0, 0, HV_FSC_PERMISSION(3));
    map(r0, 14, 48, 0x600000000000, 3, 0x40024000 | PAGE | AF | AP(0), 1ull << 62);
    expect("APTable read-only", &cpu, 0x600000000000, HV_ACC_WRITE, 1, 0, HV_FSC_PERMISSION(3));
    expect("APTable read-only: read", &cpu, 0x600000000000, HV_ACC_READ, 1, 0x40024000, 0);

    /* TTBR1, 39-bit: starts at level 1. */
    map(r1, 14, 39, 0xffffffc012340000, 3, 0x40028000 | PAGE | AF, 0);
    expect("TTBR1 page", &cpu, 0xffffffc012343210, HV_ACC_READ, 1, 0x4002b210, 0);
    expect("TTBR1: hole between ranges", &cpu, 0xffff000012340000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 |= 1u << 23;
    expect("EPD1 disables TTBR1 walks", &cpu, 0xffffffc012343210, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 &= ~(1ull << 23);

    /* Non-RAM mappings do not enter the TLB. */
    uint64_t pa;
    hv_tlb_flush(&cpu);
    hv_mmu_access(&cpu, 0x100004000, HV_ACC_READ, 1, &pa);
    checks++;
    /* 0x40008000 is not RAM here, so nothing may be filled */
    if ((*hv_tlb_ent(&cpu, (0x100004000 >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1)).read_tag != HV_TLB_INVALID) {
        printf("  FAIL TLB filled for non-RAM\n");
        failures++;
    }

    /* 4 KB granule, 39-bit TTBR0 (levels 1-3): pages, 2 MB and 1 GB blocks. */
    pt_next = 2 * 65536;
    uint64_t r4 = alloc_table();
    cpu.ttbr0_el1 = r4;
    cpu.tcr_el1 = 25 | 0u << 14 | 1u << 23 | 5ull << 32;
    map(r4, 12, 39, 0x12345000, 3, (PT_PA + 0xf0000) | PAGE | AF, 0);
    expect("4K page", &cpu, 0x12345678, HV_ACC_READ, 1, PT_PA + 0xf0678, 0);
    map(r4, 12, 39, 0x40200000, 2, 0x80400000 | BLOCK | AF, 0);
    expect("4K: 2 MB block", &cpu, 0x40212345, HV_ACC_READ, 1, 0x80412345, 0);
    map(r4, 12, 39, 0x4000000000 - 0x40000000, 1, 0xc0000000 | BLOCK | AF, 0);
    expect("4K: 1 GB block", &cpu, 0x3fc0123456, HV_ACC_READ, 1, 0xc0123456, 0);
    hv_tlb_flush(&cpu);
    hv_mmu_access(&cpu, 0x12345678, HV_ACC_READ, 1, &pa);
    checks++;
    if ((*hv_tlb_ent(&cpu, (0x12345678 >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1)).read_tag == HV_TLB_INVALID) {
        printf("  FAIL a 4K RAM mapping did not enter the 4K TLB\n");
        failures++;
    }

    /* 64 KB granule, 42-bit TTBR0 (levels 2-3): pages and 512 MB blocks. */
    uint64_t r6 = alloc_table();
    cpu.ttbr0_el1 = r6;
    cpu.tcr_el1 = 22 | 1u << 14 | 1u << 23 | 5ull << 32;
    map(r6, 16, 42, 0x123450000, 3, 0x40050000 | PAGE | AF, 0);
    expect("64K page", &cpu, 0x12345abcd, HV_ACC_READ, 1, 0x4005abcd, 0);
    map(r6, 16, 42, 0x200000000, 2, 0x60000000 | BLOCK | AF, 0);
    expect("64K: 512 MB block", &cpu, 0x21234abcd, HV_ACC_READ, 1, 0x7234abcd, 0);
    map(r6, 16, 42, 0x300000000, 3, 0x40060000 | BLOCK | AF, 0);
    expect("block descriptor at level 3 is invalid", &cpu, 0x300000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(3));

    /* TLBI RVAE1IS: 6 pages of 4 KB from the base drop, the ones after stay; also for a kernel range. */
    {
        static const uint64_t bases[2] = {0x100000000ull, 0xfffffe0012340000ull};
        for (int b = 0; b < 2; b++) {
            hv_tlb_flush(&cpu);
            int table = (bases[b] >> 55) & 1 ? 1 : 0;
            for (int k = 0; k < 8; k++) {
                uint64_t va = bases[b] + ((uint64_t)k << HV_TLB_PAGE_BITS);
                HvTlbEntry *t = &(*hv_tlb_ent(&cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table));
                t->read_tag = va - HV_TLB_ADJ;
                t->addend = 0;
            }
            cpu.el = 1;
            cpu.x[1] = 5ull << 48 | 1ull << 46 | 0ull << 44 | 2ull << 39 | ((bases[b] >> 12) & 0x1fffffffffull);
            hv_sysreg_sys(&cpu, 0xd5088221u, 0); /* tlbi rvae1is, x1 */
            for (int k = 0; k < 8; k++) {
                uint64_t va = bases[b] + ((uint64_t)k << HV_TLB_PAGE_BITS);
                int dropped = (*hv_tlb_ent(&cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table)).read_tag == HV_TLB_INVALID;
                checks++;
                if (dropped != (k < 6)) {
                    printf("  FAIL range TLBI, base %llx page %d: %s\n", (unsigned long long)bases[b], k,
                           dropped ? "dropped" : "kept");
                    failures++;
                }
            }
        }
    }

    /* A big kernel-range TLBI drops the kernel pages in the range and keeps the rest, the processes' entries included
       (it used to flush everything). 512 pages goes page by page, 6144 pages by a scan. */
    {
        static const struct { uint32_t scale, num, pages; } ranges[2] = {{1, 7, 512}, {2, 2, 6144}};
        const uint64_t base = 0xfffffe0040000000ull;
        for (int r = 0; r < 2; r++) {
            hv_tlb_flush(&cpu);
            const int32_t ks[6] = {0, 1, (int32_t)ranges[r].pages / 2, (int32_t)ranges[r].pages - 1, (int32_t)ranges[r].pages, (int32_t)ranges[r].pages + 300};
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << HV_TLB_PAGE_BITS);
                HvTlbEntry *t = hv_tlb_ent(&cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
                t->read_tag = va - HV_TLB_ADJ;
                t->addend = 0;
            }
            uint64_t uva = 0x100000000ull + ((uint64_t)7000 << HV_TLB_PAGE_BITS); /* a process's page, in a slot outside the range's */
            HvTlbEntry *u = hv_tlb_ent(&cpu, (uva >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
            u->read_tag = uva - HV_TLB_ADJ;
            u->addend = 0;
            cpu.el = 1;
            cpu.x[1] = 0ull << 48 | 1ull << 46 | (uint64_t)ranges[r].scale << 44 | (uint64_t)ranges[r].num << 39 | ((base >> 12) & 0x1fffffffffull);
            hv_sysreg_sys(&cpu, 0xd5088221u, 0); /* tlbi rvae1is, x1 */
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << HV_TLB_PAGE_BITS);
                int dropped = hv_tlb_ent(&cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1)->read_tag == HV_TLB_INVALID;
                checks++;
                if (dropped != (ks[k] < (int32_t)ranges[r].pages)) {
                    printf("  FAIL big kernel range %u pages, page %d: %s\n", ranges[r].pages, ks[k], dropped ? "dropped" : "kept");
                    failures++;
                }
            }
            checks++;
            if (hv_tlb_ent(&cpu, (uva >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0)->read_tag == HV_TLB_INVALID) {
                printf("  FAIL big kernel range %u pages dropped a process's entry\n", ranges[r].pages);
                failures++;
            }
        }
    }

    /* A TLBI by VA and ASID forgets the indirect-branch cache entries of that page
       for that address space, and nothing else. Entries are filled the way the dispatcher does it. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t salt = cpu.ijc_salt[0];
        static const uint64_t vas[3] = {0x100004010ull, 0x100004ffcull, 0x100008010ull}; /* page P twice, then page Q */
        uint64_t *ents[3];
        static HvBlock fake[3];
        for (int i = 0; i < 3; i++) {
            fake[i] = (HvBlock){.va = vas[i], .flags = 0, .code = (uint32_t *)(uintptr_t)0x1234};
            hv_ijc_fill(&cpu, &fake[i]);
            ents[i] = m.percpu[0].ijc + (size_t)hv_ijc_index(vas[i] ^ salt) * 2;
        }
        hv_tlb_flush_va_asid(&cpu, 0x100004000ull, 7);
        int want[3] = {0, 0, 1};
        for (int i = 0; i < 3; i++) {
            checks++;
            if ((ents[i][0] != 0) != want[i]) {
                printf("  FAIL branch cache after TLBI of page P: entry %d %s\n", i, ents[i][0] ? "kept" : "dropped");
                failures++;
            }
        }
        /* Another address space's TLBI of page Q leaves this one's entry alone. */
        hv_tlb_flush_va_asid(&cpu, 0x100008000ull, 9);
        checks++;
        if (!ents[2][0]) {
            printf("  FAIL another ASID's TLBI dropped our entry\n");
            failures++;
        }
        hv_tlb_flush_va_asid(&cpu, 0x100008000ull, -1); /* all address spaces */
        checks++;
        uint64_t now = vas[2] ^ cpu.ijc_salt[0]; /* what a lookup would compare against now */
        if (m.percpu[0].ijc[(size_t)hv_ijc_index(now) * 2] == now) {
            printf("  FAIL an all-ASID TLBI kept the entry\n");
            failures++;
        }
    }

    /* Windows 11 ARM64 TCR.A1 == 1 process switch (ASID in TTBR1[63:48], TTBR0[63:48] == 0):
       KiSwapProcess switches TTBR1 -> (0, KPA_SYS), TTBR0 -> PA_B, TTBR1 -> (ASID_B, KPA_B).
       Verify:
       1. Switching back to (ASID_A, PA_A) restores Process A's stashed user TLB entry.
       2. Reusing freed PA_A for a new process ASID_C != ASID_A does NOT restore dead Process A's entry.
       3. Transient ASID 0 switches with no user IJC fills do not churn next_cid. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.el = 1;
        cpu.tcr_el1 = (1ull << 22) | (1ull << 36); /* A1 = 1, AS = 1 (16-bit ASID in TTBR1) */
        cpu.ttbr0_el1 = 0x40010000ull;             /* PA_A */
        cpu.ttbr1_el1 = (11ull << 48) | 0x40020000ull; /* ASID 11, KPA_A */
        hv_ijc_switch(&cpu);

        /* Simulate a user TLB fill in Process A (ASID 11, PA_A). */
        uint64_t uva = 0x7ff700001000ull;
        uint32_t sl = (uva >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
        HvTlbEntry *ue = hv_tlb_ent(&cpu, sl, 0);
        ue->read_tag = uva - HV_TLB_ADJ;
        ue->addend = 0x1234000;
        cpu.user_fills[0] = (uint16_t)hv_tlb_code(sl, 0);
        cpu.nuser_fills = 1;

        uint32_t cid_before = cpu.next_cid;

        /* KiSwapProcess A -> B (ASID 22, PA_B = 0x40030000). */
        cpu.x[0] = 0x40000000ull; /* ASID 0, KPA_SYS */
        hv_sysreg_msr(&cpu, 0xd5182020u, 0); /* msr ttbr1_el1, x0 */
        cpu.x[0] = 0x40030000ull; /* PA_B */
        hv_sysreg_msr(&cpu, 0xd5182000u, 0); /* msr ttbr0_el1, x0 */
        cpu.x[0] = (22ull << 48) | 0x40040000ull; /* ASID 22, KPA_B */
        hv_sysreg_msr(&cpu, 0xd5182020u, 0); /* msr ttbr1_el1, x0 */

        checks++;
        if (hv_tlb_ent(&cpu, sl, 0)->read_tag != HV_TLB_INVALID) {
            printf("  FAIL TCR.A1 switch A->B kept Process A's user TLB entry\n");
            failures++;
        }

        /* Switch B -> A: Process A's user TLB entry should be restored from stash. */
        cpu.x[0] = 0x40000000ull;
        hv_sysreg_msr(&cpu, 0xd5182020u, 0);
        cpu.x[0] = 0x40010000ull; /* PA_A */
        hv_sysreg_msr(&cpu, 0xd5182000u, 0);
        cpu.x[0] = (11ull << 48) | 0x40020000ull; /* ASID 11, KPA_A */
        hv_sysreg_msr(&cpu, 0xd5182020u, 0);

        checks++;
        if (hv_tlb_ent(&cpu, sl, 0)->read_tag != uva - HV_TLB_ADJ) {
            printf("  FAIL TCR.A1 switch B->A did not restore Process A's user TLB entry\n");
            failures++;
        }

        /* Now Process A exits and PA_A (0x40010000) is reused by Process C (ASID 33) without TLBI ASIDE1:
           Process C must NOT inherit Process A's stashed user TLB entry! */
        cpu.x[0] = 0x40000000ull;
        hv_sysreg_msr(&cpu, 0xd5182020u, 0);
        cpu.x[0] = 0x40010000ull; /* same PA_A! */
        hv_sysreg_msr(&cpu, 0xd5182000u, 0);
        cpu.x[0] = (33ull << 48) | 0x40020000ull; /* new ASID 33, even same KPA_A! */
        hv_sysreg_msr(&cpu, 0xd5182020u, 0);

        checks++;
        if (hv_tlb_ent(&cpu, sl, 0)->read_tag != HV_TLB_INVALID) {
            printf("  FAIL TCR.A1 reused PA_A under new ASID 33 leaked dead Process A's user TLB entry\n");
            failures++;
        }

        /* Transient ASID 0 switches with no user IJC fills must allocate at most 1 ASID-0 cid. */
        uint32_t cid_mid = cpu.next_cid;
        for (int iter = 0; iter < 100; iter++) {
            cpu.x[0] = 0x40000000ull;
            hv_sysreg_msr(&cpu, 0xd5182020u, 0);
            cpu.x[0] = 0x40050000ull + ((uint64_t)(iter & 3) << 16);
            hv_sysreg_msr(&cpu, 0xd5182000u, 0);
            cpu.x[0] = (22ull << 48) | 0x40040000ull;
            hv_sysreg_msr(&cpu, 0xd5182020u, 0);
        }
        checks++;
        if (cpu.next_cid != cid_mid || cid_mid - cid_before > 4) {
            printf("  FAIL transient ASID 0 switches churned next_cid (%u -> %u -> %u)\n",
                   cid_before, cid_mid, cpu.next_cid);
            failures++;
        }
    }

    translated_loads(&m, &cpu);
#ifndef REFERENCE_ENGINE
    kernel_switches(&m, &cpu);
#endif
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
