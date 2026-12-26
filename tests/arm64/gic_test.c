// SPDX-License-Identifier: GPL-2.0-or-later
/* Six virtual CPUs. Exercise the same MMIO, ICC and external interrupt
   interfaces as a guest. HV_GIC_ORACLE also checks every intermediate update
   under the GIC mutex, including concurrent changes. */
#include "gicv3.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

enum { N = 6, DIST = 0x08000000, ITS = 0x08080000, REDIST = 0x080a0000,
       PROPS = 0x40000000, RING = PROPS + 4096, STEPS = 16000 };
#define ICC(n,m,s) ((3u<<14) | ((n)<<7) | ((m)<<3) | (s))
enum { PMR = ICC(4,6,0), IAR0 = ICC(12,8,0), IAR1 = ICC(12,12,0),
       EOI0 = ICC(12,8,1), EOI1 = ICC(12,12,1), DIR = ICC(12,11,1),
       CTLR = ICC(12,12,4), GRP0 = ICC(12,12,6), GRP1 = ICC(12,12,7),
       SGI1R = ICC(12,11,5), SGI0R = ICC(12,11,7) };
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "GIC FAIL line %d step %u: %s\n", __LINE__, step, #expr); \
    abort(); } } while (0)

static HvMachine vm;
static HvCpu cpu[N];
static HvGic *g;
static HvGicIts *its;
static unsigned step;
static uint8_t ram[16384] __attribute__((aligned(16384)));

static unsigned rd(int c) { return REDIST + (c << 17); }
static unsigned bank(int c) { return rd(c) + 0x10000; }
static unsigned route(unsigned i) { return DIST + 0x6000 + 8*i; }
static void wr(unsigned addr, uint64_t v, unsigned size) {
    CHECK(hv_phys_write(&vm, addr, &v, size) == 0);
}
static void icc(int c, unsigned reg, uint64_t v) { vm.icc_write(&vm, &cpu[c], reg, v); }
static unsigned ack(int c, int grp) { return vm.icc_read(&vm, &cpu[c], grp ? IAR1 : IAR0); }
static unsigned lines(void) {
    unsigned mask = 0;
    for (unsigned c = 0; c < N; ++c)
        mask |= (vm.percpu[c].irq_line | vm.percpu[c].fiq_line << 8) << c;
    return mask;
}

static void configure(void) {
    CHECK(hv_machine_init(&vm, 1<<20) == 0);
    CHECK(hv_machine_add_ram(&vm, PROPS, sizeof ram, ram, 0) == 0);
    for (int c = 0; c < N; ++c) {
        hv_cpu_reset_index(&cpu[c], &vm, c);
        cpu[c].mpidr = c;
    }
    g = hv_gicv3_create(&vm, DIST, REDIST);
    its = hv_gicv3_its_create(&vm, g, ITS);
    wr(DIST, 3, 4);
    wr(DIST + 0x84, ~0u, 4);
    wr(DIST + 0x104, ~0u, 4);
    for (int i = 32; i < 64; i += 4) wr(DIST + 0x400 + i, 0x90909090, 4);
    for (int c = 0; c < N; ++c) {
        wr(rd(c) + 0x14, 0, 4);
        wr(rd(c) + 0x70, PROPS, 8);
        wr(rd(c), 1, 4);
        wr(bank(c) + 0x80, ~1u, 4); /* SGI 0 is group 0. */
        wr(bank(c) + 0x100, ~0u, 4);
        for (int i = 0; i < 32; i += 4) wr(bank(c) + 0x400 + i, i < 16 ? 0x30303030 : 0x80808080, 4);
        icc(c, PMR, 0xff);
        icc(c, GRP0, 1);
        icc(c, GRP1, 1);
    }
    CHECK(lines() == 0);
}

static void directed(void) {
    /* PMR masking, private IRQ, nested FIQ, and one wake per rising edge. */
    icc(3, PMR, 0x80);
    hv_gicv3_set_ppi(g, 3, 27, 1);
    CHECK(lines() == 0);
    icc(3, PMR, 0xff);
    CHECK(lines() == 8 && cpu[3].exit_req && vm.percpu[3].wake_pending);
    vm.percpu[3].wake_pending = 0;
    icc(3, PMR, 0xf0);
    CHECK(!vm.percpu[3].wake_pending && ack(3, 1) == 27);
    icc(1, SGI0R, 8);
    CHECK(lines() == (8<<8) && ack(3, 1) == 1023 && ack(3, 0) == 0);
    icc(3, EOI0, 0);
    icc(3, EOI1, 27);
    CHECK(lines() == 8);
    hv_gicv3_set_ppi(g, 3, 27, 0);
    for (int b = 0; b < 2; ++b) {
        unsigned mask = b ? 0x3f ^ 4 : 0x29;
        icc(2, SGI1R, (5ull<<24) | (b ? (1ull<<40) : mask));
        CHECK(lines() == mask);
        for (int c = 0; c < N; ++c) if (mask & (1u<<c)) {
            CHECK(ack(c, 1) == 5);
            icc(c, EOI1, 5);
        }
    }
    /* Change ownership of a still-asserted shared line, first pending, then
       active. Split EOI must postpone delivery to the new owner until DIR. */
    hv_gicv3_set_irq(g, 37, 1);
    CHECK(lines() == 1);
    wr(route(37), 3, 8);
    CHECK(lines() == 8 && ack(3, 1) == 37);
    wr(route(37), 4, 4);
    icc(3, CTLR, 2);
    icc(3, EOI1, 37);
    CHECK(lines() == 0);
    icc(3, DIR, 37);
    CHECK(lines() == 16 && ack(4, 1) == 37);
    wr(route(37), 5, 8);
    icc(4, EOI1, 37);
    CHECK(lines() == 32);
    hv_gicv3_set_irq(g, 37, 0);
    icc(3, CTLR, 0);

    /* Deliver a real ITS interrupt to CPU 5 using the final LPI bitmap word. */
    const unsigned lpi = HV_GIC_LPI_BASE + HV_GIC_MAX_LPIS - 1;
    wr(PROPS + HV_GIC_MAX_LPIS - 1, 0x41, 1);
    uint64_t cmds[][4] = {
        {0x09, 0, (1ull<<63) | (5ull<<16) | 4, 0}, /* MAPC */
        {(3ull<<32) | 0x0a, ((uint64_t)lpi<<32) | 7, 4, 0}, /* MAPTI */
    };
    CHECK(hv_phys_write(&vm, RING, cmds, sizeof cmds) == 0);
    wr(ITS + 0x80, (1ull<<63) | RING, 8);
    wr(ITS, 1, 4);
    wr(ITS + 0x88, sizeof cmds, 8);
    hv_gicv3_its_msi(its, 3, 7);
    CHECK(lines() == 32 && ack(5, 1) == lpi);
    icc(5, EOI1, lpi);
    CHECK(lines() == 0);
}

static uint32_t next(void) {
    static uint32_t x = 0x1213abcfu;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

static void random_trace(void) {
    uint64_t actual = 0, full = 0;
    for (step = 1; step <= STEPS; step++) {
        unsigned c = next() % N, id = next() % 32, spi = 32 + id, v = next();
        HvGicCpu *k = &g->cpu[c];
        uint64_t prior = g->oracle_scans, prior_full = g->oracle_full_scans;
        switch (next() % 21) {
        case 0: case 1: case 2: hv_gicv3_set_ppi(g, c, 16 + id % 16, v & 1); break;
        case 3: icc(c, PMR, v & 0xff); break;
        case 4: icc(c, id & 1 ? GRP1 : GRP0, v & 1); break;
        case 5: icc(c, SGI1R, ((uint64_t)(id & 15)<<24) | (v & 63)); break;
        case 6: icc(c, SGI0R, (1ull<<40)); break;
        case 7: hv_gicv3_set_irq(g, spi, v & 1); break;
        case 8: hv_gicv3_pend(g, spi); break;
        case 9: wr(route(spi), v % N, 8); break;
        case 10: wr(bank(c) + 0x400 + id, v, 1); break;
        case 11: wr(bank(c) + (v & 1 ? 0x100 : 0x180), 1u << id, 4); break;
        case 12: wr(bank(c) + 0x80, v, 4); break;
        case 13: hv_gicv3_its_msi(its, 3, 7); break;
        case 14: icc(c, CTLR, v & 2); break;
        case 15: wr(DIST + 0x400 + spi, v, 1); break;
        case 16: wr(bank(c) + 0x280, v, 4); break;
        default:
            if (k->depth && (v & 1)) {
                HvGicActive top = k->stack[k->depth - 1];
                icc(c, top.group ? EOI1 : EOI0, top.intid);
                if (k->icc_ctlr & 2) icc(c, DIR, top.intid);
            } else {
                unsigned got = ack(c, !vm.percpu[c].fiq_line);
                CHECK(got == 1023 || (k->depth && k->stack[k->depth - 1].intid == got));
            }
        }
        actual += g->oracle_scans - prior;
        full += g->oracle_full_scans - prior_full;
        /* Also catch mutations that forgot to invoke the updater entirely.
           Exclude this forced rescan from the count of actual work. */
        unsigned before = lines();
        hv_gicv3_update(g);
        CHECK(lines() == before);
    }
    CHECK(actual > 0 && actual < full);
    printf("GIC %u random events, %" PRIu64 " CPU scans vs %" PRIu64 " full-scan equivalent\n",
           STEPS, actual, full);
}

/* One writer per CPU for private lines. Cross-CPU SGIs race acknowledgement
   and priority changes, with the internal oracle running under the same lock. */
static void *worker(void *arg) {
    unsigned c = (uintptr_t)arg;
    for (unsigned i = 0; i < 512; ++i) {
        icc(c, PMR, (i & 1) ? 0xff : 0x80);
        hv_gicv3_set_ppi(g, c, 27, i & 1);
        icc(c, SGI1R, (3ull<<24) | (1u<<((c+1)%N)));
        unsigned id = ack(c, 1);
        if (id != 1023) icc(c, EOI1, id);
    }
    return NULL;
}

int main(void) {
    configure();
    directed();
    pthread_t t[N];
    for (uintptr_t c = 0; c < N; ++c) CHECK(!pthread_create(&t[c], NULL, worker, (void *)c));
    for (int c = 0; c < N; ++c) CHECK(!pthread_join(t[c], NULL));
    for (int c = 0; c < N; ++c) {
        hv_gicv3_set_ppi(g, c, 27, 0);
        wr(bank(c) + 0x280, ~0u, 4);
        CHECK(g->cpu[c].depth == 0);
    }
    CHECK(!lines());
    random_trace();
    pthread_mutex_destroy(&g->mu);
    free(its);
    free(g);
    hv_machine_free(&vm);
    puts("GIC six-CPU IRQ, SGI, routing, LPI and concurrency checks passed");
    return 0;
}
