// SPDX-License-Identifier: GPL-2.0-or-later
// Controller-side version of the guest storage test. Include queue submission,
// disk service, completion and acknowledgement. Keep validation and setup
// outside the timed intervals. Results describe a warmed Linux host cache.
#include "nvme_fixture.h"
#include <time.h>

enum { MIB = 1 << 20, BLOCKS = 64, PAGE = 4096, PAGES = MIB/PAGE,
       OPS = 192, TRIALS = 3, LIST = 65536, DATA = MIB };
static NvFixture f;
static uint8_t pattern[MIB], actual[MIB];

static void check(int ok, const char *test) {
    if (!ok) {
        fprintf(stderr, "NVMe benchmark failed: %s\n", test);
        exit(1);
    }
}

static uint32_t mix(uint32_t x) {
    x ^= x << 13;
    x ^= x >> 17;
    return x ^ (x << 5);
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int order(const void *left, const void *right) {
    double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static uint8_t *page_address(unsigned page, int scatter) {
    unsigned slot = scatter ? (page * 151 + 35) % PAGES : page;
    return f.ram + DATA + slot * PAGE;
}

static void tag(uint8_t *dst, unsigned block, unsigned epoch) {
    uint32_t id = (epoch << 16) | block;
    memcpy(dst, &id, sizeof id);
}

static void sequential(int scatter, unsigned epoch, double *write, double *read) {
    uint8_t *first = page_address(0, scatter);
    uint64_t p1 = NVF_PA + (first - f.ram);
    for (unsigned p = 0; p < PAGES; ++p) {
        uint8_t *dst = page_address(p, scatter);
        memcpy(dst, pattern + p * PAGE, PAGE);
        if (p) {
            uint64_t addr = NVF_PA + (dst - f.ram);
            memcpy(f.ram + LIST + (p - 1) * 8, &addr, sizeof addr);
        }
    }
    uint64_t start = now_ns();
    for (unsigned i = 0; i < BLOCKS; ++i) {
        tag(first, i, epoch);
        check(!nvf_io(&f, 1, i * MIB, MIB, p1, NVF_PA + LIST), "sequential write");
    }
    check(!nvf_io(&f, 0, 0, 0, 0, 0), "guest flush");
    *write = BLOCKS * 1e9 / (now_ns() - start);

    // Check backing order independently so inverse DMA mistakes cannot cancel.
    for (unsigned i = 0; i < BLOCKS; ++i) {
        tag(pattern, i, epoch);
        check(!hv_disk_read(&f.disk, i * MIB, actual, MIB) &&
              !memcmp(actual, pattern, MIB), "sequential disk content");
    }
    memset(f.ram + DATA, 0, MIB);
    uint64_t elapsed = 0;
    for (unsigned i = 0; i < BLOCKS; ++i) {
        start = now_ns();
        int status = nvf_io(&f, 2, i * MIB, MIB, p1, NVF_PA + LIST);
        elapsed += now_ns() - start;
        check(!status, "sequential read");
        tag(pattern, i, epoch);
        for (unsigned p = 0; p < PAGES; ++p)
            check(!memcmp(page_address(p, scatter), pattern + p * PAGE, PAGE), "guest read content");
    }
    *read = BLOCKS * 1e9 / elapsed;
}

static void random_io(unsigned epoch) {
    uint32_t seed = 77;
    double ns[OPS];
    uint8_t *buf = f.ram + DATA;
    unsigned pages[OPS];
    for (unsigned wr = 0; wr <= 1; ++wr) {
        for (unsigned i = 0; i < OPS; ++i) {
            seed += 137;
            unsigned page = pages[i] = mix(seed) % (PAGES * BLOCKS);
            if (wr) tag(buf, page, epoch + 1);
            uint64_t start = now_ns();
            int status = nvf_io(&f, wr ? 1 : 2, page * PAGE, PAGE, NVF_PA + DATA, 0);
            ns[i] = (double)(now_ns() - start);
            check(!status, "random I/O");
            if (!wr) {
                tag(pattern, page / PAGES, epoch);
                check(!memcmp(buf, pattern + (page % PAGES) * PAGE, PAGE), "random read content");
            }
        }
        const char *name = wr ? "write" : "read";
        qsort(ns, OPS, sizeof *ns, order);
        printf("METRIC nvme_4k_%s %.4f us\n", name, (ns[OPS/2 - 1]+ns[OPS/2]) / 2000.0);
        printf("METRIC nvme_4k_%s_p95 %.4f us\n", name, ns[(OPS*95 + 99)/100 - 1] / 1000.0);
    }
    for (unsigned i = 0; i < OPS; ++i) {
        tag(buf, pages[i], epoch + 1);
        check(!hv_disk_read(&f.disk, pages[i] * PAGE, actual, PAGE) &&
              !memcmp(actual, buf, PAGE), "random write content");
    }
}

int main(void) {
    check(!nvf_init(&f, BLOCKS * MIB), "temporary fixture");
    hv_knob[HV_K_FLUSH] = 1;
    puts("Virtual NVMe / temporary 64 MiB backing / deferred guest flush / warm host cache");
    uint32_t r = 77;
    for (unsigned i = 0; i < MIB; ++i) pattern[i] = (uint8_t)(r = mix(r));
    for (unsigned i = 0; i < BLOCKS; ++i)
        check(!hv_disk_write(&f.disk, i * MIB, pattern, MIB), "populate");
    check(!hv_disk_sync(&f.disk), "initial sync");
    unsigned epoch = 0;
    for (int scatter = 0; scatter <= 1; ++scatter) {
        double write[TRIALS], read[TRIALS];
        for (int i = 0; i < TRIALS; ++i)
            sequential(scatter, ++epoch, &write[i], &read[i]);
        qsort(write, TRIALS, sizeof *write, order);
        qsort(read, TRIALS, sizeof *read, order);
        const char *layout = scatter ? "scatter_" : "";
        printf("METRIC nvme_%swrite %.3f MiB/s\n", layout, write[TRIALS/2]);
        printf("METRIC nvme_%sread %.3f MiB/s\n", layout, read[TRIALS/2]);
    }
    random_io(epoch);
    uint64_t expected_bytes = 2ull * TRIALS * BLOCKS * MIB + OPS * PAGE;
    check(f.nv->rd_bytes == expected_bytes && f.nv->wr_bytes == expected_bytes, "transfer accounting");
    nvf_close(&f);
    return 0;
}
