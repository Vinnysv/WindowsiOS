// SPDX-License-Identifier: GPL-2.0-or-later
// Linux ARM64. The qemu-user test backend changes permissions on the entire
// mapping during publication, so concurrent translation requires real ARM.
#include <stdio.h>
#ifdef HV_TEST_QEMU
int main(void) {
    puts("compile storm skipped on qemu-user");
    return 0;
}
#else
#include "dispatch.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { CPUS = 6, WAVES = 64, BLOCKS = 64, WORDS = 32, STEPS = 10,
       TOTAL = WAVES * BLOCKS, BASE = 0x1000000 };
_Static_assert(HV_MAX_CPUS >= CPUS && WORDS == 3 * STEPS + 2, "storm layout");
static HvMachine m;
static HvCpu cpus[CPUS];
static _Alignas(16384) uint32_t image[TOTAL * WORDS];
static _Alignas(16384) char stacks[CPUS][16384];
static pthread_barrier_t go;
static uint64_t expected[CPUS][WAVES];

typedef struct {
    unsigned id;
    uint64_t start[WAVES], end[WAVES], sum;
} Task;

static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static uint64_t seed(unsigned id, unsigned wave) {
    return UINT64_C(0x9e3779b97f4a7c15) * (1 + id * WAVES + wave);
}

// Every wave starts at a previously unseen PC. Each block has its own
// immediate operands and a terminating jump over a padding instruction.
// A wave's last jump targets the same dispatcher stop for every CPU.
static void prepare(void) {
    for (unsigned b = 0; b < TOTAL; ++b) {
        uint32_t *p = image + b * WORDS;
        for (unsigned j = 0; j < STEPS; ++j) {
            *p++ = 0x91000000u | ((b + j) & 4095u) << 10; // add x0,x0,#imm
            *p++ = 0xca404400u;                             // eor x0,x0,x0,lsr #17
            *p++ = 0x8b000c00u;                             // add x0,x0,x0,lsl #3
        }
        unsigned next = (b + 1) % BLOCKS ? b + 1 : TOTAL;
        *p = 0x14000000u | (uint32_t)(image + next * WORDS - p);
        p[1] = 0xd503201fu;
    }
    for (unsigned i = 0; i < CPUS; ++i) {
        for (unsigned w = 0; w < WAVES; ++w) {
            uint64_t v = seed(i, w);
            for (unsigned b = 0; b < BLOCKS; ++b)
                for (unsigned j = 0; j < STEPS; ++j) {
                    v += (w * BLOCKS + b + j) & 4095u;
                    v = (v ^ (v >> 17)) * 9;
                }
            expected[i][w] = v;
        }
    }
}

static void *worker(void *arg) {
    Task *t = arg;
    HvCpu *c = &cpus[t->id];
    for (unsigned w = 0; w < WAVES; ++w) {
        c->pc = BASE + w * BLOCKS * WORDS * 4;
        c->x[0] = seed(t->id, w);
        pthread_barrier_wait(&go);
        t->start[w] = now_ns();
        int rc = hv_run(c);
        t->end[w] = now_ns();
        if (rc != HV_EXIT_HALT || c->pc != m.stop_pc || c->x[0] != expected[t->id][w]) {
            fprintf(stderr, "compile storm cpu=%u wave=%u rc=%d pc=%" PRIx64
                    " result=%" PRIx64 " expected=%" PRIx64 "\n",
                    t->id, w, rc, c->pc, c->x[0], expected[t->id][w]);
            exit(1);
        }
        t->sum += c->x[0];
    }
    return NULL;
}

static uint64_t trial(unsigned n, int warm) {
    pthread_t threads[CPUS];
    Task tasks[CPUS] = {0};
    if (pthread_barrier_init(&go, NULL, n)) abort();
    for (unsigned i = 0; i < n; ++i) {
        tasks[i].id = i;
        if (pthread_create(&threads[i], NULL, worker, &tasks[i])) abort();
    }
    uint64_t checksum = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (pthread_join(threads[i], NULL)) abort();
        checksum += tasks[i].sum;
    }
    pthread_barrier_destroy(&go);
    for (size_t i = 0; i < sizeof m.compiling / sizeof m.compiling[0]; ++i) {
        if (m.compiling[i]) {
            fprintf(stderr, "compile storm left claim %zu after join\n", i);
            exit(1);
        }
    }
    // Wall time per wave excludes the barrier and validation.
    uint64_t elapsed = 0;
    for (unsigned w = 0; w < WAVES; ++w) {
        uint64_t first = UINT64_MAX, last = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (tasks[i].start[w] < first) first = tasks[i].start[w];
            if (tasks[i].end[w] > last) last = tasks[i].end[w];
        }
        elapsed += last - first;
    }
    if (!elapsed || m.nblocks != TOTAL || m.stats.translations != TOTAL || m.stats.block_flushes) {
        fprintf(stderr, "compile storm blocks=%d expected=%d translations=%" PRIu64
                " flushes=%" PRIu64 "\n", m.nblocks, TOTAL, m.stats.translations, m.stats.block_flushes);
        exit(1);
    }
    printf("compile workers=%u coalesce=%d %s ms=%.3f Mblocks/s=%.3f checksum=%016" PRIx64 "\n",
           n, !m.no_coalesce, warm ? "warm" : "cold", elapsed / 1e6,
           n * TOTAL * 1000.0 / elapsed, checksum);
    return checksum;
}

static void check(unsigned n, int disable) {
    if (hv_machine_init(&m, 32u << 20) ||
        hv_machine_add_ram(&m, BASE, sizeof image, image, 1)) exit(1);
    m.no_coalesce = disable;
    m.stop_pc = BASE + sizeof image;
    for (unsigned i = 0; i < n; ++i) {
        hv_cpu_reset_index(&cpus[i], &m, i);
        cpus[i].el = cpus[i].spsel = 0;
        cpus[i].sp = (uintptr_t)(stacks[i] + sizeof stacks[i]);
    }
    uint64_t cold = trial(n, 0);
    uint64_t placed = 0, saved = 0, contended = 0;
    for (unsigned i = 0; i < n; ++i) {
        placed += m.percpu[i].compile_placed;
        saved += m.percpu[i].compile_saved;
        contended += m.percpu[i].compile_contended;
    }
    uint64_t warm = trial(n, 1), final = 0;
    for (unsigned i = 0; i < n; ++i) final += m.percpu[i].compile_placed;
    // Duplicate frequency depends on the scheduler. Only missed publication
    // or a warm retranslation is a failure.
    printf("compile placed=%" PRIu64 " saved=%" PRIu64 " contended=%" PRIu64 "\n",
           placed, saved, contended);
    if (cold != warm || placed < TOTAL || placed != final ||
        (n == 1 && placed != TOTAL) || ((disable || n == 1) && (saved || contended))) {
        fprintf(stderr, "unexpected placement count or warm checksum mismatch\n");
        exit(1);
    }
    hv_machine_free(&m);
}

int main(void) {
    alarm(20);
    prepare();
    check(1, 0);
    check(CPUS, 1);
    check(CPUS, 0);
    alarm(0);
    return 0;
}
#endif
