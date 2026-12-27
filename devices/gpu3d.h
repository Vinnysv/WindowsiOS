// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <sys/uio.h>
#include "virtio.h"
#include "fb_display.h"
#define VIRGL_RENDERER_UNSTABLE_APIS 1
#include "virgl/virglrenderer.h"
#define HV3_FUNCS(F) F(init) F(cleanup) F(reset) F(poll) F(get_cap_set) F(fill_caps) \
 F(resource_create) F(resource_unref) F(context_create_with_flags) F(context_destroy) \
 F(submit_cmd) F(transfer_read_iov) F(transfer_write_iov) F(resource_attach_iov) \
 F(resource_detach_iov) F(create_fence) F(ctx_attach_resource) F(ctx_detach_resource) \
 F(resource_get_info) F(resource_create_blob) F(resource_map) F(resource_unmap) \
 F(resource_get_map_info) F(context_create_fence) F(create_handle_for_scanout) \
 F(release_handle_for_scanout) F(force_ctx_0) F(get_cursor_data)
typedef struct Hv3API {
#define HV3_FN(name) __typeof__(&virgl_renderer_##name) name;
    HV3_FUNCS(HV3_FN)
#undef HV3_FN
} Hv3API;
enum { H3_OK=0x1100, H3_INFO=0x1102, H3_CAP=0x1103, H3_MAP=0x1106,
       H3_ERR=0x1200, H3_NOMEM, H3_HEAD, H3_RES, H3_CTX, H3_PARAM };
enum { H3_MAX_CMD=16*1024*1024, H3_MAX_REPLY=1024*1024, H3_CAPSETS=4,
       H3_MAX_RES=8192, H3_MAX_CTX=512, H3_BAR=2 };
#define H3_BAR_SIZE (1ull<<30)
typedef struct Hv3Header {uint32_t op,flags; uint64_t fence; uint32_t ctx,ring;} Hv3Header;
typedef struct Hv3Resource {
    uint32_t id,format,width,height,depth,blob_mem,blob_flags;
    uint64_t size,offset;
    void *mapping;
    struct iovec *iov;
    uint32_t niov;
} Hv3Resource;
typedef struct Hv3Context {uint32_t id,cap;} Hv3Context;
typedef struct Hv3Cap {uint32_t id,version,bytes;} Hv3Cap;
typedef struct Hv3 {
    HvVirtio *v;
    HvFbDisplay *display;
    Hv3API api;
    struct virgl_renderer_callbacks callbacks;
    Hv3Cap caps[H3_CAPSETS];
    uint32_t ncaps;
    Hv3Resource resources[H3_MAX_RES];
    Hv3Context contexts[H3_MAX_CTX];
    uint64_t backing_bytes;
    void *fences,*scanout,*runtime,*aperture;
    /* Small working set of retained native views for a rotating flip chain. */
    struct { uint32_t id; void *view; } scanout_views[3];
    unsigned next_view;
    uint32_t scanout_id;
    uint64_t commands,submits,errors;
    uint32_t last_error;
    void (*notify_ready)(HvMachine *);
    void (*notify_owner)(HvVirtio *); /* instead of it, when the queue has its own thread */
    uint8_t *scanout_scratch;
    size_t scanout_capacity;
} Hv3;
#ifdef __cplusplus
extern "C" {
#endif
// Commands accept the complete copied guest packet including Hv3Header.
// out points to the response BODY after the 24 byte header. *len starts
// at capacity and is set to payload bytes on success, zero for H3_OK.
#define H3_CMD(name) uint32_t name(Hv3 *g,const uint8_t *cmd,uint32_t size,uint8_t *out,uint32_t *len)
H3_CMD(hv3_caps_cmd);
H3_CMD(hv3_context_cmd);
H3_CMD(hv3_resource_cmd);
H3_CMD(hv3_blob_cmd);
H3_CMD(hv3_transfer_cmd);
H3_CMD(hv3_display_cmd);
Hv3Resource *hv3_resource(Hv3 *g,uint32_t id);
Hv3Resource *hv3_new_resource(Hv3 *g,uint32_t id);
void hv3_drop_resource(Hv3 *g,Hv3Resource *r);
Hv3Context *hv3_context(Hv3 *g,uint32_t id);
int hv3_backing(Hv3 *g,Hv3Resource *r,const uint8_t *entries,uint32_t count);
void hv3_free_backing(Hv3 *g,Hv3Resource *r);
int hv3_unmap(Hv3 *g,Hv3Resource *r);
int hv3_discover(Hv3 *g);
int hv3_runtime_init(Hv3 *g);
int hv3_runtime_status(void);
int hv3_venus_available(Hv3 *g);
void hv3_runtime_close(Hv3 *g);
void hv3_make_current(Hv3 *g);
int hv3_egl_init(Hv3 *g);
int hv3_egl_bind(Hv3 *g);
void hv3_egl_unbind(Hv3 *g);
void hv3_cancel_context(Hv3 *g, uint32_t ctx);
void hv3_egl_close(Hv3 *g);
int hv3_aperture_init(Hv3 *g);
void hv3_aperture_close(Hv3 *g);
int hv3_aperture_map(Hv3 *g,uint32_t id,uint64_t offset,void *ptr,uint64_t size);
void hv3_aperture_unmap(Hv3 *g,uint32_t id);
void hv3_add_shm(HvVirtio *v);
int hv3_fences_init(Hv3 *g);
void hv3_fences_reset(Hv3 *g);
int hv3_fences_pending(Hv3 *g);
int hv3_async_only(Hv3 *g);
void hv3_fences_close(Hv3 *g);
// 1 deferred, 0 immediate, -1 failed. Deferred completion takes a copy.
int hv3_defer(Hv3 *g,const HvVirtqElem *elem,const Hv3Header *reply);
void hv3_poll(Hv3 *g);
unsigned hv3_retire(Hv3 *g); // the same without the interrupt: how many completed
void hv3_fence(void *cookie,uint32_t token);
void hv3_context_fence(void *cookie,uint32_t ctx,uint32_t ring,uint64_t token);
void hv3_clear_scanout(Hv3 *g);
void hv3_forget_view(Hv3 *g,uint32_t id);
void hv3_display_close(Hv3 *g);
void hv3_cursor(Hv3 *g,const uint8_t *cmd,uint32_t size);
Hv3 *hv3_start(HvVirtio *v,HvFbDisplay *display);
void hv3_stop(Hv3 *g);
void hv3_reset(Hv3 *g);
int hv3_control(Hv3 *g,const HvVirtqElem *elem); // bytes written, -1 for deferred
// Failures by request and reply, request in the high half. Zero ends the list.
enum { H3_ERROR_KINDS=12 };
void hv3_error_kinds(uint32_t kind[H3_ERROR_KINDS],uint32_t count[H3_ERROR_KINDS]);
void hv3_errors_reset(void);
// Surfaces shared by Windows processes: ranges, mapped bytes, bytes that would
// otherwise be mapped again, renderer allocations that had to wait.
void hv3_shared_stats(uint64_t out[4]);
/* Shared surfaces between programs: SharedOrderCount in scripts/dxmt_shared_order.inc. */
enum { H3_ORDER_COUNTS = 9 };
void hv3_order_stats(uint64_t out[H3_ORDER_COUNTS]);
#ifdef __cplusplus
}
#endif
