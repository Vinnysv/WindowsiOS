// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "machine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HV_GPU_WINDOW_BYTES (UINT64_C(1) << 30)
typedef struct HvGpuPin { void *owner; } HvGpuPin;

/* A cheap routing hint. The pin rechecks the BAR and mapping under the
   lifetime lock. No pointer from this interface may enter the TLB. */
static inline int hv_gpu_contains(const HvMachine *m, uint64_t pa) {
    if (!m) return 0;
    uint64_t base = __atomic_load_n(&m->gpu_window.base, __ATOMIC_ACQUIRE);
    return base && pa - base < HV_GPU_WINDOW_BYTES;
}

void hv_gpu_bar_update(HvMachine *m, uint64_t base, int enabled);

/* One contiguous access within a 4 KiB guest page. A successful pin must
   be released by the same thread before calling into a device or blocking.
   A failed pin is empty. */
uint8_t *hv_gpu_pin(HvMachine *m, uint64_t pa, size_t len, HvGpuPin *pin);
void hv_gpu_unpin(HvGpuPin *pin);

/* Return 1 on success, 0 outside the active BAR, -1 on an invalid access.
   A transfer spanning pages is checked in full before any bytes change. */
int hv_gpu_xfer(HvMachine *m, uint64_t pa, void *buf, size_t len, int write);

#ifdef __cplusplus
}
#endif
