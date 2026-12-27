// SPDX-License-Identifier: GPL-2.0-or-later
// Synchronous guest queue driver for the real controller. Allocate the
// fixture statically: HvMachine includes a large code lookup table.
#ifndef WINDOWS_IOS_NVME_FIXTURE_H
#define WINDOWS_IOS_NVME_FIXTURE_H
#include "nvme.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sched.h>
#include <unistd.h>

#define NVF_PA 0x40000000ull
enum { NVF_RAM = 8 << 20, NVF_DEPTH = 64 };
typedef struct {
    HvMachine m;
    HvGic *gic;
    HvPcie *bus;
    HvNvme *nv;
    HvDisk disk;
    uint8_t *ram;
    uint16_t cid, tail[2], phase[2];
} NvFixture;

static void nvf_reg(NvFixture *f, uint64_t off, uint64_t val, unsigned size) {
    HvPciDev *p = &f->nv->pci;
    p->bar_write(p, 0, off, val, size);
}

/* A single in-flight command per queue is enough to exercise the same
   doorbells, DMA, interrupts, and completion phase wraps as the guest. */
static int nvf_submit(NvFixture *f, unsigned qid, const uint32_t cmd[16]) {
    if (qid > 1) return -1;
    unsigned slot = f->tail[qid], next = (slot + 1) % NVF_DEPTH;
    uint8_t *sq = f->ram + 4096 * (1 + 2*qid);
    uint8_t *cq = sq + 4096;
    uint32_t words[16], result[4];
    memcpy(words, cmd, sizeof words);
    words[0] = (words[0] & 0xffff) | ((uint32_t)++f->cid << 16);
    memcpy(sq + slot * sizeof words, words, sizeof words);
    nvf_reg(f, 0x1000 + 8*qid, next, 4);
    /* It may complete on another thread. The phase bit comes last. */
    const uint32_t *status = (const uint32_t *)(cq + slot * sizeof result) + 3;
    for (long spins = 0; ((__atomic_load_n(status, __ATOMIC_ACQUIRE) >> 16) & 1) != f->phase[qid]; spins++) {
        /* Sleeping here would be timed as the controller's. */
        if (spins > 20000000) break;
        if (spins > 100) sched_yield();
    }
    memcpy(result, cq + slot * sizeof result, sizeof result);
    if (result[2] != ((qid << 16) | next) || (result[3] & 0xffff) != f->cid ||
        ((result[3] >> 16) & 1) != f->phase[qid]) {
        fprintf(stderr, "invalid completion q=%u slot=%u cid=%u result=%x/%x\n",
                qid, slot, f->cid, result[2], result[3]);
        return -1;
    }
    nvf_reg(f, 0x1004 + 8*qid, next, 4);
    f->tail[qid] = next;
    if (!next) f->phase[qid] ^= 1;
    return (int)(result[3] >> 17);
}

static int nvf_io(NvFixture *f, uint8_t opcode, uint64_t off, uint32_t len,
                  uint64_t prp1, uint64_t prp2) {
    if ((off & 511) || (len & 511) || len > (65536u * 512u) || (opcode && !len)) return -1;
    uint32_t cmd[16] = {
        [0]=opcode, [1]=1, [6]=(uint32_t)prp1, [7]=(uint32_t)(prp1 >> 32),
        [8]=(uint32_t)prp2, [9]=(uint32_t)(prp2 >> 32),
        [10]=(uint32_t)(off >> 9), [11]=(uint32_t)(off >> 41), [12]=len ? len/512 - 1 : 0
    };
    return nvf_submit(f, 1, cmd);
}

static int nvf_reset(NvFixture *f) {
    nvf_reg(f, 0x14, 0, 4);
    memset(f->ram + 4096, 0, 4 * 4096);
    f->tail[0] = f->tail[1] = 0;
    f->phase[0] = f->phase[1] = 1;
    nvf_reg(f, 0x24, (NVF_DEPTH - 1) * 0x10001u, 4);
    nvf_reg(f, 0x28, NVF_PA + 4096, 8);
    nvf_reg(f, 0x30, NVF_PA + 8192, 8);
    nvf_reg(f, 0x14, 0x460001u, 4); /* 64-byte SQEs, 16-byte CQEs, 4 KiB pages */
    uint32_t create[16] = {[0]=5, [6]=NVF_PA + 16384, [10]=1 | ((NVF_DEPTH-1) << 16), [11]=3};
    if (nvf_submit(f, 0, create)) return -1;
    create[0] = 1;
    create[6] = NVF_PA + 12288;
    create[11] = 0x10001u;
    return nvf_submit(f, 0, create);
}

static void nvf_close(NvFixture *f) {
    if (f->nv) {
#ifdef HV_NVME_WORKERS
        hv_nvme_stop(f->nv);
#else
        free(f->nv->io_buf);
#endif
        pthread_mutex_destroy(&f->nv->mu);
        free(f->nv);
    }
    free(f->bus);
    if (f->gic) pthread_mutex_destroy(&f->gic->mu);
    free(f->gic);
    hv_disk_close(&f->disk);
    hv_machine_free(&f->m);
    free(f->ram);
}

static int nvf_init(NvFixture *f, uint64_t size) {
    memset(f, 0, sizeof *f);
    f->disk.fd = -1;
    if (!size || size > INT64_MAX || hv_machine_init(&f->m, 4u << 20)) return -1;
    char name[] = "/tmp/windowsios-nvme-XXXXXX";
    f->disk.fd = mkstemp(name);
    if (f->disk.fd < 0 || unlink(name) || ftruncate(f->disk.fd, (off_t)size)) goto fail;
    f->disk.size = size;
    f->ram = aligned_alloc(16384, NVF_RAM);
    if (!f->ram || hv_machine_add_ram(&f->m, NVF_PA, NVF_RAM, f->ram, 0)) goto fail;
    memset(f->ram, 0, NVF_RAM);
    f->gic = hv_gicv3_create(&f->m, 0x08000000, 0x08100000);
    f->bus = hv_pcie_create(&f->m, f->gic, 0x10000000, 1u<<20, 0x20000000, 1u<<24, 64);
    f->nv = hv_nvme_create(&f->m, f->bus, &f->disk, "TEST");
    if (!f->nv || nvf_reset(f)) goto fail;
    return 0;
fail:
    nvf_close(f);
    return -1;
}
#endif
