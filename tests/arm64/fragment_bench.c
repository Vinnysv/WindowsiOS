// SPDX-License-Identifier: GPL-2.0-or-later
/* Run the Windows-compiled CPU fixture at EL0 with stage-1 translation.
   Only the mapping of the 4 KiB stack pages changes between scenarios.
   Guest code and data VAs, their PAs, and host pointers are all distinct. */
#include "harness.h"
#include <inttypes.h>
#include <stdlib.h>
#include <time.h>

DECLARE_PROGRAM(win_terrain);
extern const char bench_programs_begin[], bench_programs_finish[];

enum {
    PAGE = 4096, TEXT_VA = 0x20000, STACK_VA = 0x100000, PA = 0x800000,
    TEXT_FRAME = 4, STACK_FRAME = 64, STACK_PAGES = 16, FRAMES = 32,
    TRIALS = 5, CHECKSUM = 2321190, WORKERS = 6,
};
static HvMachine m;
static HvCpu native, cpu;
static _Alignas(16384) unsigned char ram[(STACK_FRAME + WORKERS * FRAMES) * PAGE];
static _Alignas(16384) unsigned char reference[STACK_PAGES * PAGE];
static const char *const names[] = {"contiguous", "separated", "shuffled"};

static unsigned frame(unsigned layout, unsigned page) {
    /* Include forward and backward displacements in the permuted case. */
    if (!layout) return page;
    if (layout == 1) return 2 * page;
    return (page * 11 + 7) % STACK_PAGES;
}

static uint64_t text_va(const char *label) {
    return TEXT_VA + (uintptr_t)label - (uintptr_t)bench_programs_begin;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return 1000.0 * t.tv_sec + 1e-6 * t.tv_nsec;
}

static double median(double *samples) {
    for (int i = 1; i < TRIALS; i++) {
        double x = samples[i];
        int j = i;
        while (j && samples[j - 1] > x) {
            samples[j] = samples[j - 1];
            j--;
        }
        samples[j] = x;
    }
    return samples[TRIALS / 2];
}

static int trial(unsigned layout, unsigned phase, double *tn, double *tj) {
    unsigned sp = 10 * PAGE + phase;
    memset(reference, 0x35, sizeof reference);
    memset(ram + STACK_FRAME * PAGE, 0x35, FRAMES * PAGE);
    seed_cpu(&native, 19, (uintptr_t)reference + sp);
    hv_cpu_reset(&cpu, &m); /* resets translation lookaside buffers between alignments */
    seed_cpu(&cpu, 19, STACK_VA + sp);
    cpu.pc = text_va(win_terrain);
    cpu.el = cpu.spsel = 0;
    cpu.cpacr_el1 = 3u << 20;
    cpu.ttbr0_el1 = PA;
    cpu.tcr_el1 = 25 | 1u << 23 | 5ull << 32;
    cpu.mair_el1 = 0xff;
    cpu.sctlr_el1 |= 1;

    double start = now_ms();
    hv_native_run(&native, win_terrain_native);
    *tn = now_ms() - start;
    start = now_ms();
    int ret = hv_run(&cpu);
    *tj = now_ms() - start;
    if (ret != HV_EXIT_HALT || cpu.pc != m.stop_pc || cpu.esr_el1 ||
        cpu.sp != STACK_VA + sp || native.sp != (uintptr_t)reference + sp ||
        cpu.x[0] != CHECKSUM || native.x[0] != CHECKSUM || cpu.x[5] != native.x[5]) {
        fprintf(stderr, "fragment %s phase=%u stop=%d pc=%" PRIx64
                " esr=%" PRIx64 " checksum=%" PRIu64 " expected=%" PRIu64 "\n",
                names[layout], phase, ret, cpu.pc, cpu.esr_el1, cpu.x[0], native.x[0]);
        return 1;
    }
    /* The 32-byte caller and 48-byte callee save areas contain return
       addresses that differ by design. Verify the entire remaining stack,
       including the 21,384-byte tile and all unmapped gap canaries. */
    uint32_t used = 0;
    for (unsigned p = 0; p < STACK_PAGES; p++) {
        unsigned f = frame(layout, p);
        used |= 1u << f;
        const unsigned char *page = ram + (STACK_FRAME + f) * PAGE;
        unsigned offset = p * PAGE;
        unsigned low = sp - 80 <= offset ? 0 : sp - 80 - offset;
        unsigned high = sp <= offset ? 0 : sp - offset;
        if (low > PAGE) low = PAGE;
        if (high > PAGE) high = PAGE;
        if (memcmp(page, reference + offset, low) ||
            memcmp(page + high, reference + offset + high, PAGE - high)) {
            fprintf(stderr, "fragment %s phase=%u stack page %u differs\n", names[layout], phase, p);
            return 1;
        }
    }
    for (unsigned f = 0; f < FRAMES; f++) {
        if (used & (1u << f)) continue;
        for (unsigned i = 0; i < PAGE; i++)
            if (ram[(STACK_FRAME + f) * PAGE + i] != 0x35) {
                fprintf(stderr, "fragment %s gap page %u changed\n", names[layout], f);
                return 1;
            }
    }
    return 0;
}

#ifndef HV_TEST_QEMU
/* Shared guest text and page tables. Give each worker a separate shuffled
   stack and compare the full wall time for a fixed amount of work. */
#include <pthread.h>
static HvCpu workers[WORKERS];
static pthread_barrier_t ready;
enum { REPEATS = 5 };
typedef struct {
    int id, ok;
    uint64_t sp;
    double start, finish;
} Work;
static void *run_worker(void *arg) {
    Work *w = arg;
    HvCpu *c = &workers[w->id];
    pthread_barrier_wait(&ready);
    w->start = now_ms();
    for (int i = 0; i < REPEATS; i++) {
        c->pc = text_va(win_terrain);
        if (hv_run(c) != HV_EXIT_HALT || c->pc != m.stop_pc || c->sp != w->sp ||
            c->esr_el1 || c->x[0] != CHECKSUM) return NULL;
    }
    w->finish = now_ms();
    w->ok = 1;
    return NULL;
}
static int guard(uint64_t *leaf) {
    for (unsigned id = 0; id < WORKERS; id++) {
        for (unsigned page = 0; page < STACK_PAGES; page++) {
            unsigned dst = STACK_FRAME + id * FRAMES + frame(2, page);
            leaf[STACK_VA / PAGE + id * STACK_PAGES + page] =
                (PA + dst * PAGE) | 0x443u | (1ull << 54);
        }
    }
    for (int count = 1; count <= WORKERS; count += WORKERS-1) {
        double times[TRIALS];
        for (int t = -1; t < TRIALS; t++) {
            pthread_t threads[WORKERS];
            Work jobs[WORKERS] = {0};
            if (pthread_barrier_init(&ready,NULL,count)) return 1;
            for (int id = 0; id < count; id++) {
                HvCpu *c = &workers[id];
                hv_cpu_reset_index(c, &m, id);
                unsigned off = ((t+1)*816 + id*304) & (PAGE-1);
                jobs[id].id = id;
                jobs[id].sp = STACK_VA + (STACK_PAGES*id+10)*PAGE + off;
                seed_cpu(c, 19, jobs[id].sp);
                c->el = c->spsel = 0;
                c->cpacr_el1 = 3u << 20;
                c->ttbr0_el1 = PA;
                c->tcr_el1 = 25 | 1u << 23 | 5ull << 32;
                c->mair_el1 = 0xff;
                c->sctlr_el1 |= 1;
            }
            for (int id = 0; id < count; id++)
                if (pthread_create(&threads[id],NULL,run_worker,&jobs[id])) abort();
            double first = 1e30, last = 0;
            for (int id = 0; id < count; id++) {
                if (pthread_join(threads[id],NULL) || !jobs[id].ok) return 1;
                if (first > jobs[id].start) first = jobs[id].start;
                if (last < jobs[id].finish) last = jobs[id].finish;
            }
            pthread_barrier_destroy(&ready);
            if (t >= 0) times[t] = last - first;
        }
        printf("cpu_guard %d %.3f\n",count,median(times));
    }
    return 0;
}
#endif

int main(void) {
    if (hv_machine_init(&m, 32 << 20) || hv_machine_add_ram(&m, PA, sizeof ram, ram, 0)) return 1;
    m.stop_pc = text_va(win_terrain_end);
    m.stop_pc2 = 0x400; /* stop on synchronous exception from EL0 */
    size_t size = (uintptr_t)bench_programs_finish - (uintptr_t)bench_programs_begin;
    if (!size || size > (STACK_FRAME - TEXT_FRAME) * PAGE) return 1;
    memcpy(ram + TEXT_FRAME * PAGE, bench_programs_begin, size);
    uint64_t *root = (void *)ram, *mid = (void *)(ram + PAGE), *leaf = (void *)(ram + 2 * PAGE);
    root[0] = (PA + PAGE) | 3;
    mid[0] = (PA + 2 * PAGE) | 3;
    for (unsigned p = 0; p * PAGE < size; p++)
        leaf[TEXT_VA / PAGE + p] = (PA + (TEXT_FRAME + p) * PAGE) | 0x4c3u; /* EL0 RX */

#ifndef HV_TEST_QEMU
    if (getenv("HV_CPU_GUARD")) {
        int result = guard(leaf);
        hv_machine_free(&m);
        return result;
    }
#endif
    for (unsigned layout = 0; layout < 3; layout++) {
        for (unsigned p = 0; p < STACK_PAGES; p++)
            leaf[STACK_VA / PAGE + p] = (PA + (STACK_FRAME + frame(layout, p)) * PAGE)
                                       | 0x443u | (1ull << 54); /* EL0 RW, UXN */
        hv_flush_blocks(&m);
        double cold_native, cold_jit, tn[TRIALS], tj[TRIALS];
        if (trial(layout, 192, &cold_native, &cold_jit)) return 1;
        uint64_t events[5] = {0};
        for (unsigned i = 0; i < TRIALS; i++) {
            unsigned phase = (i * 816) & (PAGE - 1); /* 16-byte aligned SP */
            if (trial(layout, phase, &tn[i], &tj[i])) return 1;
#ifdef HV_CPU_PROFILE
            for (unsigned k = 0; k < 5; k++) events[k] += cpu.profile[k];
#endif
        }
        printf("frag_%s native %.3f ms jit %.3f ms checksum=%d\n",
               names[layout], median(tn), median(tj), CHECKSUM);
        printf("cold %s native %.3f ms jit %.3f ms\n", names[layout], cold_native, cold_jit);
#ifdef HV_CPU_PROFILE
        printf("profile %s affine_fast=%" PRIu64 " affine_split=%" PRIu64
               " affine_miss=%" PRIu64 " counted_fast=%" PRIu64 " counted_miss=%" PRIu64 "\n",
               names[layout], events[0], events[1], events[2], events[3], events[4]);
        const char *strict = getenv("HV_REQUIRE_PROFILE");
        if (strict && atoi(strict) && (!events[0] || !events[3] || !!events[1] != !!layout)) {
            fprintf(stderr, "fragment %s unexpected runtime path coverage\n", names[layout]);
            return 1;
        }
#else
        (void)events;
#endif
    }
    hv_machine_free(&m);
    return 0;
}
