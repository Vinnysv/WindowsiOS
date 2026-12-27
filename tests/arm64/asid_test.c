// SPDX-License-Identifier: GPL-2.0-or-later
/* Switch between two Windows-style EL0 address spaces. Both run the same
   translated loop at the same virtual address, with distinct physical
   backing for every data page. Include save, restore and any refills in
   the time for a switched scan. No pointer chasing or file I/O here. */
#include "dispatch.h"
#include "mmu.h"
#include "sysreg.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { PAGE = 4096, PAGES = 8192, PA = 0x100000, DATA = 0x200000,
       CODE = 0x10000, TEXT_PAGE = 48, FIRST_DATA = 64, PROBE = 3865 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint64_t ram[FIRST_DATA + 2 * PAGES][PAGE/8];
static int wide;

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr,"ASID failure at line %d: %s\n",__LINE__,#expr); exit(1); \
} } while (0)

static uint64_t pa(unsigned frame) { return PA + frame * PAGE; }
static unsigned frame(unsigned process, unsigned page) {
    return FIRST_DATA + process * PAGES + page;
}
static unsigned root(unsigned process) { return 20 * process; }
static unsigned asid(unsigned process) { return 0x400 + process; }
static uint64_t *pte(unsigned process, unsigned page) {
    return &ram[root(process) + 3 + page / 512][page % 512];
}
static HvTlbEntry *entry(uint64_t va) {
    return hv_tlb_ent(&cpu, (va / PAGE) & (HV_TLB_SIZE - 1), 0);
}
static void map(unsigned process) {
    unsigned r = root(process);
    ram[r][0] = pa(r + 1) | 3;
    for (unsigned i = 0; i <= PAGES / 512; ++i)
        ram[r + 1][i] = pa(r + 2 + i) | 3;
    ram[r + 2][CODE / PAGE] = pa(TEXT_PAGE) | 0x4c3; /* EL0 RX */
    for (unsigned i = 0; i < PAGES; ++i) {
        unsigned f = frame(process, i);
        *pte(process, i) = pa(f) | 0x443 | (1ull << 54); /* EL0 RW, UXN */
        ram[f][0] = f;
    }
}

static void activate(unsigned process, unsigned id) {
    /* TCR.A1: Windows changes TTBR0 while TTBR1 carries a transient zero ASID. */
    cpu.el = cpu.spsel = 1;
    cpu.x[0] = 0;
    hv_sysreg_msr(&cpu, 0xd5182020u, 0);
    cpu.x[0] = pa(root(process));
    hv_sysreg_msr(&cpu, 0xd5182000u, 0);
    cpu.x[0] = (uint64_t)id << 48;
    hv_sysreg_msr(&cpu, 0xd5182020u, 0);
    cpu.el = cpu.spsel = 0;
    CHECK(hv_mmu_ukey(&cpu) == (id ? ((uint64_t)id << 48) | pa(root(process)) : 0));
}
static void select_user(unsigned process) { activate(process, asid(process)); }

static void scan(unsigned first, unsigned pages, uint64_t sum, unsigned fsc) {
    cpu.pc = CODE;
    cpu.x[1] = pages;
    cpu.x[2] = DATA + first * PAGE;
    cpu.x[4] = 0;
    cpu.esr_el1 = cpu.elr_el1 = cpu.far_el1 = 0;
    CHECK(hv_run(&cpu) == HV_EXIT_HALT);
    CHECK(cpu.x[4] == sum);
    if (fsc) {
        CHECK(cpu.el == 1 && cpu.pc == machine.stop_pc2 && cpu.elr_el1 == CODE);
        CHECK(cpu.far_el1 == DATA + first * PAGE && cpu.esr_el1 == (0x92000000u | fsc));
        cpu.el = cpu.spsel = 0;
    } else {
        CHECK(!cpu.el && cpu.pc == machine.stop_pc && !cpu.x[1]);
        CHECK(cpu.x[2] == DATA + (first + pages) * PAGE);
    }
}
static void full_scan(unsigned process, unsigned pages) {
    uint64_t expected = (uint64_t)pages * (2 * frame(process, 0) + pages - 1) / 2;
    scan(0, pages, expected, 0);
}
static void present(unsigned process, unsigned page, int cached) {
    uint64_t va = DATA + page * PAGE;
    HvTlbEntry *e = entry(va);
    CHECK(e->read_tag == (cached ? va - HV_TLB_ADJ : HV_TLB_INVALID));
    if (cached) CHECK(va + e->addend == (uintptr_t)ram[frame(process,page)]);
    if (hv_dense_reads()) {
        HvTlbRead *r = &cpu.tlb_read[(va / PAGE) & (HV_TLB_SIZE - 1)];
        CHECK(r->read_tag == e->read_tag && (!cached || r->addend == e->addend));
    }
}
static void correctness(void) {
    const uint64_t va = DATA + PROBE * PAGE;
    uint64_t got, *p = pte(0, PROBE), original = *p;
    select_user(0);
    for (unsigned i = 0; i < 3 * HV_USER_FILLS; i++) {
        CHECK(!hv_mmu_access(&cpu, va, HV_ACC_READ, 0, &got));
        CHECK(got == pa(frame(0, PROBE)));
    }
    if (wide) CHECK(cpu.nuser_fills == 1);
    select_user(1);
    present(1, PROBE, 0);
    select_user(0);
    present(0, PROBE, wide);
    full_scan(0, PAGES);
    select_user(1);
    full_scan(1, PAGES);

    /* Revoke the inactive mapping before returning to its process. */
    *p = original & ~0xc0ull;
    hv_tlb_flush_va_asid(&cpu, va, asid(0));
    select_user(0);
    present(0, PROBE, 0);
    scan(PROBE, 1, 0, HV_FSC_PERMISSION(3));
    *p = original;
    hv_tlb_flush_va(&cpu, va);
    full_scan(0, PAGES);
    select_user(1);
    *p = *pte(1, PROBE);
    CHECK(hv_tlbi_drop_remote_va(&cpu, va, asid(0)) == 1);
    select_user(0);
    present(0, PROBE, 0);
    scan(PROBE, 1, frame(1, PROBE), 0);
    *p = original;
    hv_tlb_flush_user_range(&cpu, va - PAGE, 3 * PAGE);
    present(0, PROBE, 0);
    scan(PROBE, 1, frame(0, PROBE), 0);

    /* A saved writable translation must lose write permission if a page
       becomes code while the owner is switched out. */
    hv_tlb_flush(&cpu);
    CHECK(!hv_mmu_access(&cpu, va, HV_ACC_WRITE, 0, &got));
    CHECK(entry(va)->write_tag == va - HV_TLB_ADJ);
    select_user(1);
    unsigned pg = frame(0, PROBE);
    machine.main_ram->code_pages[pg] = 1;
    machine.main_ram->code_lines[pg] = 1;
    hv_tlb_protect_code_page(&cpu, machine.main_ram, pg);
    select_user(0);
    present(0, PROBE, 1);
    CHECK(entry(va)->write_tag == HV_TLB_INVALID);
    hv_dma_written(&machine, pa(pg), PAGE);
    CHECK(!machine.main_ram->code_pages[pg]);

    /* A transient ASID 0 may not populate the subsequent process's cache. */
    hv_tlb_flush(&cpu);
    activate(0, 0);
    scan(PROBE, 1, frame(0, PROBE), 0);
    select_user(1);
    present(1, PROBE, 0);
    scan(PROBE, 1, frame(1, PROBE), 0);
}

static uint64_t ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static void benchmark(unsigned pages, unsigned rounds) {
    hv_tlb_flush(&cpu);
    for (int i = 0; i < 4; ++i) {
        select_user(i & 1);
        if (i >= 2)
            for (unsigned p = 0; p < pages; ++p)
                present(i & 1, p, wide || pages <= 256);
        full_scan(i & 1, pages);
    }
    uint64_t start = ticks();
    for (unsigned i = 0; i < rounds; ++i) {
        select_user(i & 1);
        full_scan(i & 1, pages);
    }
    uint64_t elapsed = ticks() - start;
    printf("ASID wide=%d dense=%d table-major=%d pages=%u switched scan %.3f us, %.2f ns/page\n",
           wide, hv_dense_reads(), hv_tlb_tmajor, pages,
           (double)elapsed / rounds / 1000, (double)elapsed / rounds / pages);
}

int main(void) {
    const char *mode = getenv("HV_WIDE_ASID");
    CHECK(!hv_machine_init(&machine, 4u << 20));
    CHECK(!hv_machine_add_ram(&machine, PA, sizeof ram, ram, 0));
    hv_cpu_reset(&cpu, &machine);
    wide = cpu.pc_state->user_slots != NULL;
    if (mode) CHECK(wide == !!atoi(mode));
    map(0);
    map(1);
    uint32_t code[] = {
        0xf9400043, /* ldr x3,[x2] */
        0x8b030084, /* add x4,x4,x3 */
        0x91400442, /* add x2,x2,#1,lsl #12 */
        0x71000421, /* subs w1,w1,#1 */
        0x54ffff81, /* b.ne start */
    };
    memcpy(ram[TEXT_PAGE], code, sizeof code);
    machine.stop_pc = CODE + sizeof code;
    machine.stop_pc2 = 0x400;
    cpu.tcr_el1 = 25 | (1ull << 22) | (1ull << 23) | (5ull << 32) | (1ull << 36);
    cpu.sctlr_el1 |= 1;
    cpu.mair_el1 = 0xff;
    correctness();
    benchmark(256, 256);
    benchmark(PAGES, 16);
    hv_machine_free(&machine);
    return 0;
}
