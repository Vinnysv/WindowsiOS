#ifndef WINVM_NVME_H
#define WINVM_NVME_H

#include <pthread.h>
#include <stdint.h>

#include "disk.h"
#include "pcie.h"

#define HV_NVME_MAX_QUEUES 17 /* 0: Admin, 1..16: I/O */
#define HV_NVME_WORKERS 4     /* transfers in the background at once */

typedef struct HvNvmeSq {
    uint64_t pa;
    uint16_t size;  /* number of 64-byte entries */
    uint16_t head;
    uint16_t tail;
    uint16_t cqid;
    int valid;
} HvNvmeSq;

typedef struct HvNvmeCq {
    uint64_t pa;
    uint16_t size;  /* number of 16-byte entries */
    uint16_t head;
    uint16_t tail;
    uint16_t irq_vec;
    uint8_t phase;
    uint8_t ien;
    uint8_t irq_pending;
    uint16_t outstanding; /* I/O commands fetched whose completion the guest has not taken */
    int valid;
} HvNvmeCq;

/* What one transfer at a time needs: slot 0 for a CPU, the others for the workers. */
typedef struct HvNvmeScratch {
    struct HvNvme *nv;
    struct HvNvmePlan *plan;
    uint8_t *io_buf;
    uint32_t io_buf_cap;
    pthread_t thread;
} HvNvmeScratch;

typedef struct HvNvme {
    HvPciDev pci;
    HvMachine *m;
    HvDisk *disk;
    /* The registers, the queues and what follows them. Not held during a
       transfer, nor while taking the device lock: a holder of that one may
       take this one. */
    pthread_mutex_t mu;
    pthread_cond_t work, quiet;
    int busy;     /* commands fetched and not completed */
    int hold;     /* someone waits for `quiet`: fetch nothing more */
    int settling; /* the same, for all that is submitted */
    int waiting;  /* idle workers */
    int workers, stopping, admin_running;
    uint16_t next_queue;
    HvNvmeScratch scratch[1 + HV_NVME_WORKERS];
    char serial[24];

    uint64_t cap;
    uint32_t vs;
    uint32_t intms;
    uint32_t cc;
    uint32_t csts;
    uint32_t aqa;
    uint64_t asq;
    uint64_t acq;

    uint32_t temp_thresh;
    uint32_t arb_feat;
    uint32_t pm_feat;
    uint32_t vwc_feat;
    uint32_t num_queues_feat;

    HvNvmeSq sq[HV_NVME_MAX_QUEUES];
    HvNvmeCq cq[HV_NVME_MAX_QUEUES];

    uint64_t rd_bytes, wr_bytes;
} HvNvme;

HvNvme *hv_nvme_create(HvMachine *m, HvPcie *bus, HvDisk *disk, const char *serial);
/* With the CPUs stopped: wait for all that they have submitted. */
void hv_nvme_quiesce(HvNvme *nv);
/* Finish what the guest has submitted and end the workers. */
void hv_nvme_stop(HvNvme *nv);

#endif
