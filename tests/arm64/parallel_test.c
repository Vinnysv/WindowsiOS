// SPDX-License-Identifier: GPL-2.0-or-later
// Linux/ARM64 only. The qemu-user host flips permissions on the whole JIT
// region while writing, so it must never run the concurrent emitter.
#ifdef HV_TEST_QEMU
#include <stdio.h>
int main(void) {
    puts("parallel skipped on qemu-user");
    return 0;
}
#else
#include "dispatch.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { WORKERS = 6, PAGE_BYTES = 16384, WORDS = PAGE_BYTES / 8, TRIALS = 3 };
_Static_assert(HV_MAX_CPUS >= WORKERS, "Six guest CPUs required");

// Normal AArch64 calling convention, no harness globals or stack accesses.
// x0 = private array, x1 = shared counter, x2 = rounds, x3 = seed, x4 = words.
// The native call returns at parallel_stop. All guest CPUs stop there instead.
extern uint64_t parallel_body(uint64_t *, uint64_t *, uint64_t, uint64_t, uint64_t);
extern const char parallel_stop[];
__asm__(
    ".pushsection .text\n"
    ".p2align 14\n"
    ".global parallel_body, parallel_stop\n"
    "parallel_body:\n"
    "1: mov x9,x0\n"
    "   mov x5,x4\n"
    "2: ldr x8,[x9],#8\n"
    "   eor x3,x3,x8\n"
    "   add x3,x3,x3,lsl #3\n"
    "   eor x3,x3,x3,lsr #17\n"
    "   stur x3,[x9,#-8]\n"
    "   subs x5,x5,#1\n"
    "   b.ne 2b\n"
    "3: ldaxr x10,[x1]\n"
    "   add x10,x10,#1\n"
    "   stlxr w11,x10,[x1]\n"
    "   cbnz w11,3b\n"
    "   subs x2,x2,#1\n"
    "   b.ne 1b\n"
    "   mov x0,x3\n"
    "   b parallel_stop\n"
    "parallel_stop: ret\n"
    ".p2align 14\n"
    ".popsection\n");

static HvMachine machine;
static HvCpu cpus[WORKERS];
static _Alignas(PAGE_BYTES) struct {
    uint64_t shared[WORDS];
    uint64_t data[WORKERS][WORDS];
    uint64_t stack[WORKERS][WORDS];
} ram;
static uint64_t expected[WORKERS][WORDS], answers[WORKERS];
static pthread_barrier_t ready;

typedef struct {
    unsigned id, rounds, words;
    int jit, failed;
    uint64_t result, start, end;
} Task;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static uint64_t seed(unsigned id) {
    return UINT64_C(0x9e3779b97f4a7c15) * (id + 1);
}

static void init_data(uint64_t *p, unsigned id) {
    for (unsigned j = 0; j < WORDS; ++j) p[j] = seed(id) ^ (j * UINT64_C(0x123456789));
}

// Independent reference, including the untouched tail of each private array.
static void reference(unsigned id, unsigned rounds, unsigned words) {
    uint64_t v = seed(id);
    init_data(expected[id], id);
    for (unsigned r = 0; r < rounds; ++r) {
        for (unsigned j = 0; j < words; ++j) {
            v = 9 * (v ^ expected[id][j]);
            v ^= v >> 17;
            expected[id][j] = v;
        }
    }
    answers[id] = v;
}

static void *worker(void *arg) {
    Task *t = arg;
    HvCpu *c = &cpus[t->id];
    pthread_barrier_wait(&ready);
    uint64_t start = now_ns();
    if (t->jit) {
        int ret = hv_run(c);
        t->failed = ret != HV_EXIT_HALT || c->pc != machine.stop_pc ||
                    c->x[2] || c->x[11] || c->sp != (uintptr_t)(ram.stack[t->id] + WORDS);
        t->result = c->x[0];
    } else {
        t->result = parallel_body(ram.data[t->id], ram.shared, t->rounds, seed(t->id), t->words);
    }
    t->end = now_ns();
    t->start = start;
    return NULL;
}

static double trial(unsigned count, unsigned rounds, unsigned words, int jit) {
    pthread_t threads[WORKERS];
    Task tasks[WORKERS];
    memset(ram.shared, 0, sizeof ram.shared);
    if (pthread_barrier_init(&ready, NULL, count)) abort();
    for (unsigned id = 0; id < count; ++id) {
        tasks[id] = (Task){ .id = id, .rounds = rounds, .words = words, .jit = jit };
        init_data(ram.data[id], id);
        if (!jit) continue;
        // Registration and reset mutate shared machine metadata. Finish them
        // serially before launching any worker, including the first cold run.
        HvCpu *c = &cpus[id];
        hv_cpu_reset_index(c, &machine, id);
        c->el = c->spsel = 0;
        c->pc = (uintptr_t)parallel_body;
        c->sp = (uintptr_t)(ram.stack[id] + WORDS);
        c->x[0] = (uintptr_t)ram.data[id];
        c->x[1] = (uintptr_t)ram.shared;
        c->x[2] = rounds;
        c->x[3] = seed(id);
        c->x[4] = words;
    }
    for (unsigned id = 0; id < count; ++id)
        if (pthread_create(&threads[id], NULL, worker, &tasks[id])) abort();
    for (unsigned id = 0; id < count; ++id)
        if (pthread_join(threads[id], NULL)) abort();
    pthread_barrier_destroy(&ready);
    uint64_t first = UINT64_MAX, last = 0;
    for (unsigned id = 0; id < count; ++id) {
        Task *t = &tasks[id];
        if (t->failed || t->result != answers[id] ||
            memcmp(ram.data[id], expected[id], sizeof expected[id])) {
            fprintf(stderr, "parallel failed jit=%d id=%u pc=%" PRIx64 " result=%" PRIx64
                    " expected=%" PRIx64 "\n", jit, id, cpus[id].pc, t->result, answers[id]);
            exit(1);
        }
        if (t->start < first) first = t->start;
        if (t->end > last) last = t->end;
    }
    if (ram.shared[0] != count * rounds) {
        fprintf(stderr, "parallel failed jit=%d total=%" PRIu64 " expected=%u\n",
                jit, ram.shared[0], count * rounds);
        exit(1);
    }
    return (last - first) / 1e6;
}

static double median(double *d) {
    double x = d[0], y = d[1], z = d[2];
    if (x > y) { x = d[1]; y = d[0]; }
    return z < x ? x : z > y ? y : z;
}

int main(void) {
    if (hv_machine_init(&machine, 32u << 20) ||
        hv_machine_add_ram(&machine, (uintptr_t)parallel_body, PAGE_BYTES, (void *)parallel_body, 1) ||
        hv_machine_add_ram(&machine, (uintptr_t)&ram, sizeof ram, &ram, 0)) return 1;
    machine.stop_pc = (uintptr_t)parallel_stop;
    machine.chain = 1;
    // First round starts all six CPUs on the same untranslated instructions.
    // Warm timings exclude that round, but it receives the same result checks.
    const unsigned sizes[] = {6, 2, 1};
    for (unsigned kind = 0; kind < 2; ++kind) {
        unsigned words = kind ? 2 : WORDS, rounds = kind ? 32768 : 1024;
        for (unsigned i = 0; i < WORKERS; ++i) reference(i, rounds, words);
        for (unsigned s = 0; s < sizeof sizes / sizeof *sizes; ++s) {
            unsigned n = sizes[s];
            double times[2][TRIALS];
            uint64_t sum = 0;
            for (unsigned i = 0; i < n; ++i) sum += answers[i];
            for (int jit = 0; jit <= 1; ++jit) trial(n, rounds, words, jit);
            for (int k = 0; k < TRIALS; ++k) {
                for (int phase = 0; phase < 2; ++phase) {
                    int jit = (k + phase) & 1;
                    times[jit][k] = trial(n, rounds, words, jit);
                }
            }
            printf("parallel %s workers=%u native_ms=%.3f jit_ms=%.3f checksum=%016" PRIx64
                   " increments=%u\n", kind ? "contention" : "compute", n, median(times[0]),
                   median(times[1]), sum, rounds * n);
        }
    }
    hv_machine_free(&machine);
    return 0;
}
#endif
