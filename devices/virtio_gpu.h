/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WINDOWSIOS_VIRTIO_GPU_H
#define WINDOWSIOS_VIRTIO_GPU_H

#include "fb_display.h"
#include "virtio.h"

/* Optional rendering support is negotiated independently of the 2D display.
   A failed 3D request leaves an unattached device for diagnostics only. */
HvVirtio *hv_virtio_gpu_create(HvMachine *m, HvPcie *bus, HvFbDisplay *display);
/* Poll with dev_mu held. Stop after the last vCPU is joined. */
void hv_virtio_gpu_poll(HvVirtio *v);
void hv_virtio_gpu_set_output(unsigned width, unsigned height);
uint32_t hv_virtio_gpu_output(void);
void hv_virtio_gpu_retry_output(void);
uint32_t hv_virtio_gpu_mode_events(void);
uint32_t hv_virtio_gpu_mode_acks(void);
void hv_virtio_gpu_stop(HvVirtio *v);
/* -1 failed, 0 off, 1 Direct3D, 3 Direct3D and Vulkan. These describe the
   host backend, not whether a Windows driver has submitted work. */
int hv_virtio_gpu_status(HvVirtio *v);
void hv_virtio_gpu_stats(HvVirtio *v, uint64_t *commands, uint64_t *submits, uint64_t *errors);
uint32_t hv_virtio_gpu_last_error(HvVirtio *v);

#endif
