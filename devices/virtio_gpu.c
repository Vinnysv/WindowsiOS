/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "virtio_gpu.h"

#include <stdlib.h>
#include <string.h>

#if HV_WDDM
#include "gpu3d.h"
#endif

/* VirtIO 1.2 §5.7, split queues and little-endian commands. */
enum {
    GPU_GET_DISPLAY_INFO = 0x0100,
    GPU_CREATE_2D = 0x0101,
    GPU_UNREF = 0x0102,
    GPU_SET_SCANOUT = 0x0103,
    GPU_FLUSH = 0x0104,
    GPU_TRANSFER = 0x0105,
    GPU_ATTACH_BACKING = 0x0106,
    GPU_DETACH_BACKING = 0x0107,
    GPU_GET_EDID = 0x010a,
    GPU_UPDATE_CURSOR = 0x0300,
    GPU_MOVE_CURSOR = 0x0301,
    GPU_OK = 0x1100,
    GPU_DISPLAY_INFO = 0x1101,
    GPU_EDID = 0x1104,
    GPU_ERR_UNSPEC = 0x1200,
    GPU_ERR_OUT_OF_MEMORY = 0x1201,
    GPU_ERR_SCANOUT = 0x1202,
    GPU_ERR_RESOURCE = 0x1203,
    GPU_ERR_PARAMETER = 0x1205,
    GPU_FORMAT_BGRA = 1,
    GPU_FORMAT_BGRX = 2,
    GPU_FLAG_FENCE = 1,
    GPU_FLAG_RING = 2,
    GPU_FEATURE_EDID = 1 << 1,
    GPU_FEATURE_3D = (1 << 0) | (1 << 3) | (1 << 4), /* VIRGL, RESOURCE_BLOB, CONTEXT_INIT */
    GPU_DEFAULT_WIDTH = 1280,
    GPU_DEFAULT_HEIGHT = 960,
    GPU_MAX_RESOURCES = 32,
    GPU_MAX_BACKING_ENTRIES = 8192,
    GPU_RESOURCE_BUDGET = 96 * 1024 * 1024,
};

typedef struct GpuHeader {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t context, ring;
} GpuHeader;

typedef struct GpuRect {
    uint32_t x, y, width, height;
} GpuRect;

typedef struct GpuBacking {
    const uint8_t *bytes;
    uint32_t offset, length;
} GpuBacking;

typedef struct GpuResource {
    uint32_t id, width, height;
    uint8_t *pixels;
    GpuBacking *backing;
    uint32_t backing_count, backing_size;
} GpuResource;

typedef struct HvGpu {
    HvVirtio virtio;
    HvFbDisplay *display;
    GpuResource resources[GPU_MAX_RESOURCES];
    size_t allocated;
    uint32_t scanout_id;
    GpuRect scanout;
    uint8_t edid[128];
    uint32_t mode;
    unsigned preferred_hz;
#if HV_WDDM
    Hv3 *renderer;
#endif
    /* The diagnostics thread never follows a renderer pointer during shutdown. */
    int status;
    uint64_t commands, submits, errors;
    uint32_t last_error;
} HvGpu;

_Static_assert(sizeof(GpuHeader) == 24, "VirtIO GPU control header");

int hv_virtio_gpu_status(HvVirtio *v) {
    HvGpu *gpu = v ? v->dev : NULL;
    return gpu ? __atomic_load_n(&gpu->status, __ATOMIC_ACQUIRE) : 0;
}

void hv_virtio_gpu_stats(HvVirtio *v, uint64_t *commands, uint64_t *submits, uint64_t *errors) {
    HvGpu *gpu = v ? v->dev : NULL;
    if (commands) *commands = gpu ? __atomic_load_n(&gpu->commands, __ATOMIC_RELAXED) : 0;
    if (submits) *submits = gpu ? __atomic_load_n(&gpu->submits, __ATOMIC_RELAXED) : 0;
    if (errors) *errors = gpu ? __atomic_load_n(&gpu->errors, __ATOMIC_RELAXED) : 0;
}

uint32_t hv_virtio_gpu_last_error(HvVirtio *v) {
    HvGpu *gpu = v ? v->dev : NULL;
    return gpu ? __atomic_load_n(&gpu->last_error, __ATOMIC_RELAXED) : 0;
}

#if HV_WDDM
static void publish_stats(HvGpu *gpu) {
    const Hv3 *g = gpu->renderer;
    __atomic_store_n(&gpu->last_error, g->last_error, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu->commands, __atomic_load_n(&g->commands, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    __atomic_store_n(&gpu->submits, __atomic_load_n(&g->submits, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    __atomic_store_n(&gpu->errors, __atomic_load_n(&g->errors, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
}

static int uses_3d(const HvGpu *gpu) {
    return gpu->renderer && gpu->renderer->ncaps &&
           (gpu->virtio.driver_features & GPU_FEATURE_3D) == GPU_FEATURE_3D;
}
#endif

// One connector. The UIKit thread publishes only a size. Device changes
// and the configuration IRQ run on the queue owner with dev_mu held.
static uint32_t desired_mode;
uint32_t hv_virtio_gpu_output(void) { return __atomic_load_n(&desired_mode,__ATOMIC_ACQUIRE); }
static uint32_t resend_output;
static uint32_t mode_events,mode_acks;
void hv_virtio_gpu_retry_output(void) {
    __atomic_store_n(&resend_output,1,__ATOMIC_RELEASE);
}
uint32_t hv_virtio_gpu_mode_events(void) { return __atomic_load_n(&mode_events,__ATOMIC_RELAXED); }
uint32_t hv_virtio_gpu_mode_acks(void) { return __atomic_load_n(&mode_acks,__ATOMIC_RELAXED); }
void hv_virtio_gpu_set_output(unsigned width,unsigned height) {
    uint32_t mode=0;
    if (width>=640 && height>=480 && width<=HV_DISPLAY_MAX_WIDTH && height<=HV_DISPLAY_MAX_HEIGHT)
        mode=(width<<16)|height;
    __atomic_store_n(&desired_mode,mode,__ATOMIC_RELEASE);
}
static void make_edid(uint8_t edid[128], unsigned hz, uint32_t mode);

static void clear_display_event(HvVirtio *v,uint32_t off,uint64_t val,unsigned size) {
    if (off==4 && size && (val & 1u) && (v->config[0]&1u)) {
        v->config[0]&=~1u;
        __atomic_add_fetch(&mode_acks,1,__ATOMIC_RELAXED);
    }
}

void hv_virtio_gpu_poll(HvVirtio *v) {
#if HV_WDDM
    HvGpu *gpu = v ? v->dev : NULL;
    if (gpu && gpu->renderer && gpu->status>0) {
        uint32_t next=__atomic_load_n(&desired_mode,__ATOMIC_ACQUIRE);
        int resend=(v->status&4) && __atomic_load_n(&resend_output,__ATOMIC_ACQUIRE) &&
                   __atomic_exchange_n(&resend_output,0,__ATOMIC_ACQ_REL);
        if (next!=gpu->mode || (next && resend)) {
            gpu->mode=next;
            make_edid(gpu->edid,gpu->preferred_hz,next);
            ++v->config_gen;
            if (v->status & 4) {
                __atomic_add_fetch(&mode_events,1,__ATOMIC_RELAXED);
                v->config[0]|=1;
                if (hv_pci_msix_enabled(&v->pci)) hv_pci_msix_notify(&v->pci,v->config_msix_vector);
                else { v->isr|=2; hv_pci_set_intx(&v->pci,1); }
            }
        }
    }
    if (!gpu || !uses_3d(gpu) || !hv3_fences_pending(gpu->renderer)) return;
    int need_egl = !hv3_async_only(gpu->renderer);
    if (need_egl && hv3_egl_bind(gpu->renderer) != 0) return;
    hv3_poll(gpu->renderer);
    if (need_egl) hv3_egl_unbind(gpu->renderer);
    publish_stats(gpu);
#else
    (void)v;
#endif
}

void hv_virtio_gpu_stop(HvVirtio *v) {
#if HV_WDDM
    HvGpu *gpu = v ? v->dev : NULL;
    if (!gpu || !gpu->renderer) return;
    Hv3 *renderer = gpu->renderer;
    publish_stats(gpu);
    gpu->renderer = NULL;
    __atomic_store_n(&gpu->status, 0, __ATOMIC_RELEASE);
    hv3_stop(renderer);
#else
    (void)v;
#endif
}

static void detailed_timing(uint8_t *d, uint32_t w, uint32_t h, unsigned hz) {
    /* Synthetic timing with reduced blanking for the virtual connector. */
    const uint32_t hb = 160, vb = 48;
    uint32_t clock = ((w + hb) * (h + vb) * hz + 5000) / 10000;
    d[0] = (uint8_t)clock;
    d[1] = (uint8_t)(clock >> 8);
    d[2] = (uint8_t)w;
    d[3] = (uint8_t)hb;
    d[4] = (uint8_t)(((w >> 8) << 4) | (hb >> 8));
    d[5] = (uint8_t)h;
    d[6] = (uint8_t)vb;
    d[7] = (uint8_t)(((h >> 8) << 4) | (vb >> 8));
    d[8] = 48;
    d[9] = 32;
    d[10] = 0x34;
    d[12] = 250;
    d[13] = 188;
    d[17] = 0x1a;
}

static void make_edid(uint8_t edid[128], unsigned hz, uint32_t mode) {
    memset(edid, 0, 128);
    const uint8_t magic[] = {0, 255, 255, 255, 255, 255, 255, 0};
    memcpy(edid, magic, sizeof magic);
    edid[8] = 0x5d; /* Vendor code WIN */
    edid[9] = 0x2e;
    edid[10] = 1;
    edid[16] = 1;
    edid[17] = 36; /* 2026 */
    edid[18] = 1;
    edid[19] = 4;
    edid[20] = 0x80; /* Digital input */
    edid[21] = 25;
    edid[22] = 19;
    edid[23] = 120; /* Gamma 2.2 */
    edid[24] = 0x06; /* sRGB and preferred timing */
    edid[35] = 0x01; /* 800 × 600 at 60 Hz */
    edid[36] = 0x08; /* 1024 × 768 at 60 Hz */
    memset(edid + 38, 1, 16);
    const uint16_t standard_widths[] = {1152, 1440, 1600, 1920};
    for (size_t i = 0; i < sizeof standard_widths / sizeof standard_widths[0]; i++) {
        edid[38 + i * 2] = (uint8_t)(standard_widths[i] / 8 - 31);
        edid[39 + i * 2] = 0x40; /* 4:3 at 60 Hz */
    }
    /* viogpu3d offers Windows only the standard timings, not the detailed
       ones. 1920 × 1080, 1600 × 900 and 1280 × 720, then 1376 × 1032, which
       leaves the checksum as it was without them. The checksum is part of
       the name Windows saves a monitor's settings under. */
    static const uint8_t wide[] = {0xd1, 0xc0, 0xa9, 0xc0, 0x81, 0xc0, 0x8d, 0x40};
    memcpy(edid + 46, wide, sizeof wide);
    /* viogpu3d derives its vsync timer from the first detailed timing.
       Keep the higher resolution alternatives at 60 Hz to avoid overflow
       in the EDID v1.4 16-bit pixel clock. */
    detailed_timing(edid + 54, mode ? mode>>16 : GPU_DEFAULT_WIDTH,
                   mode ? mode&65535 : GPU_DEFAULT_HEIGHT, mode ? 60 : hz);
    detailed_timing(edid + 72, 1920, 1080, 60);
    detailed_timing(edid + 90, 2732, 2048, 60);
    detailed_timing(edid + 108, HV_DISPLAY_MAX_WIDTH, HV_DISPLAY_MAX_HEIGHT, 60);
    uint8_t sum = 0;
    for (size_t i = 0; i < 127; i++) sum += edid[i];
    edid[127] = (uint8_t)-sum;
}

static GpuResource *find_resource(HvGpu *gpu, uint32_t id) {
    if (id)
        for (size_t i = 0; i < GPU_MAX_RESOURCES; i++)
            if (gpu->resources[i].id == id) return &gpu->resources[i];
    return NULL;
}

static void clear_scanout(HvGpu *gpu) {
    gpu->scanout_id = 0;
    hv_fb_display_clear_scanout(gpu->display);
}

static void free_resource(HvGpu *gpu, GpuResource *res) {
    if (!res->id) return;
    if (gpu->scanout_id == res->id) clear_scanout(gpu);
    gpu->allocated -= (size_t)res->width * res->height * 4;
    free(res->backing);
    free(res->pixels);
    *res = (GpuResource){0};
}

static void gpu_reset(HvVirtio *v) {
    HvGpu *gpu = v->dev;
#if HV_WDDM
    if (gpu->renderer && gpu->renderer->ncaps) {
        hv3_reset(gpu->renderer);
        if (!gpu->renderer->ncaps) __atomic_store_n(&gpu->status, -1, __ATOMIC_RELEASE);
        publish_stats(gpu);
    }
#endif
    for (size_t i = 0; i < GPU_MAX_RESOURCES; i++) free_resource(gpu, &gpu->resources[i]);
    hv_fb_display_set_cursor(gpu->display, 0, 0, 0, 0, NULL);
}

static uint32_t create_resource(HvGpu *gpu, uint32_t id, uint32_t format, uint32_t w, uint32_t h) {
    if (!id || find_resource(gpu, id)) return GPU_ERR_RESOURCE;
    if (!w || !h || w > HV_DISPLAY_MAX_WIDTH || h > HV_DISPLAY_MAX_HEIGHT ||
        (format != GPU_FORMAT_BGRA && format != GPU_FORMAT_BGRX)) return GPU_ERR_PARAMETER;
    size_t bytes = (size_t)w * h * 4;
    if (bytes > GPU_RESOURCE_BUDGET - gpu->allocated) return GPU_ERR_OUT_OF_MEMORY;
    for (size_t i = 0; i < GPU_MAX_RESOURCES; i++) {
        GpuResource *res = &gpu->resources[i];
        if (res->id) continue;
        uint8_t *pixels = calloc(1, bytes);
        if (!pixels) return GPU_ERR_OUT_OF_MEMORY;
        *res = (GpuResource){.id = id, .width = w, .height = h, .pixels = pixels};
        gpu->allocated += bytes;
        return GPU_OK;
    }
    return GPU_ERR_OUT_OF_MEMORY;
}

static uint32_t attach_backing(HvVirtio *v, const HvVirtqElem *elem, GpuResource *res, uint32_t count) {
    if (!count || count > GPU_MAX_BACKING_ENTRIES || res->backing) return GPU_ERR_PARAMETER;
    GpuBacking *spans = calloc(count, sizeof *spans);
    if (!spans) return GPU_ERR_OUT_OF_MEMORY;
    uint32_t total = 0, used = 0;
    HvRam *last_ram = NULL;
    uint64_t last_end = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct { uint64_t address; uint32_t length, padding; } entry;
        uint32_t offset = sizeof(GpuHeader) + 8 + i * sizeof entry;
        if (hv_virtq_read(v, elem, offset, &entry, sizeof entry) != sizeof entry ||
            !entry.length || entry.length > GPU_RESOURCE_BUDGET - total ||
            entry.address > UINT64_MAX - entry.length) {
            free(spans);
            return GPU_ERR_PARAMETER;
        }
        HvRam *ram = hv_ram_lookup(v->m, entry.address);
        if (!ram || !ram->host || entry.length > ram->size - (entry.address - ram->pa)) {
            free(spans);
            return GPU_ERR_PARAMETER;
        }
        /* Coalesce physical runs only within the same RAM allocation. Two
           host mappings can be adjacent without being one C object. Keep
           read-only entries separate, as on the original read path. */
        if (ram == last_ram && !ram->readonly && entry.address == last_end) {
            spans[used - 1].length += entry.length;
        } else {
            const uint8_t *bytes = ram->host + (entry.address - ram->pa);
            spans[used++] = (GpuBacking){bytes, total, entry.length};
        }
        last_ram = ram;
        last_end = entry.address + entry.length;
        total += entry.length;
    }
    if (total < (size_t)res->width * res->height * 4) {
        free(spans);
        return GPU_ERR_PARAMETER;
    }
    res->backing = spans;
    res->backing_count = used;
    res->backing_size = total;
    return GPU_OK;
}

static int valid_rect(const GpuResource *res, GpuRect r) {
    return r.width && r.height && r.x < res->width && r.y < res->height &&
           r.width <= res->width - r.x && r.height <= res->height - r.y;
}

static const uint8_t *pixel_at(const GpuResource *res, uint32_t x, uint32_t y) {
    return res->pixels + ((size_t)y * res->width + x) * 4;
}

/* Logical backing offsets are contiguous and sorted even if the guest
   pages are shuffled. Common neighboring rows stay in the same run or
   advance by one. Seek directly on a large skip between dirty rows. */
static uint32_t backing_seek(const GpuResource *res, uint32_t index, uint32_t pos) {
    const GpuBacking *spans = res->backing;
    uint32_t hi = res->backing_count;
    if (index < hi && pos < spans[index].offset + spans[index].length) return index;
    if (index < hi) index++;
    if (index < hi && pos < spans[index].offset + spans[index].length) return index;
    while (index < hi) {
        uint32_t mid = index + (hi - index) / 2;
        if (pos >= spans[mid].offset + spans[mid].length) index = mid + 1;
        else hi = mid;
    }
    return index;
}

static uint32_t transfer(const GpuResource *res, GpuRect r, uint64_t offset) {
    if (!valid_rect(res, r) || !res->backing || offset >= res->backing_size) return GPU_ERR_PARAMETER;
    uint32_t stride = res->width * 4, row_bytes = r.width * 4;
    if (offset + (uint64_t)(r.height - 1) * stride + row_bytes > res->backing_size)
        return GPU_ERR_PARAMETER;
    /* A full-width transfer has no gap between rows. The backing budget
       check above also bounds this product. Keep the resource snapshot
       separate from scanout until an explicit flush. */
    uint32_t rows = r.height;
    if (row_bytes == stride) {
        row_bytes *= rows;
        rows = 1;
    }
    uint32_t index = 0;
    for (uint32_t row = 0; row < rows; row++) {
        uint32_t pos = (uint32_t)offset + row * stride;
        uint8_t *target = res->pixels + (size_t)(r.y + row) * stride + r.x * 4;
        uint32_t left = row_bytes;
        index = backing_seek(res, index, pos);
        while (left) {
            if (index == res->backing_count) return GPU_ERR_PARAMETER;
            const GpuBacking *span = &res->backing[index];
            uint32_t start = pos - span->offset;
            uint32_t bytes = span->length - start;
            if (bytes > left) bytes = left;
            memcpy(target, span->bytes + start, bytes);
            pos += bytes;
            target += bytes;
            left -= bytes;
            if (left) index++;
        }
    }
    return GPU_OK;
}

static uint32_t flush(HvGpu *gpu, const GpuResource *res, GpuRect r) {
    if (!valid_rect(res, r)) return GPU_ERR_PARAMETER;
    if (res->id != gpu->scanout_id) return GPU_OK;
    GpuRect s = gpu->scanout;
    uint32_t x0 = r.x > s.x ? r.x : s.x;
    uint32_t y0 = r.y > s.y ? r.y : s.y;
    uint32_t x1 = r.x + r.width < s.x + s.width ? r.x + r.width : s.x + s.width;
    uint32_t y1 = r.y + r.height < s.y + s.height ? r.y + r.height : s.y + s.height;
    if (x0 < x1 && y0 < y1) {
        hv_fb_display_update_scanout(gpu->display, x0 - s.x, y0 - s.y, x1 - x0, y1 - y0,
                                     pixel_at(res, x0, y0), res->width * 4);
    }
    return GPU_OK;
}

static uint32_t set_scanout(HvGpu *gpu, uint32_t head, uint32_t id, GpuRect rect) {
    if (head != 0) return GPU_ERR_SCANOUT;
    if (!id) {
        clear_scanout(gpu);
        return GPU_OK;
    }
    GpuResource *res = find_resource(gpu, id);
    if (!res) return GPU_ERR_RESOURCE;
    if (!valid_rect(res, rect)) return GPU_ERR_PARAMETER;
    if (hv_fb_display_set_scanout(gpu->display, rect.width, rect.height,
                                  pixel_at(res, rect.x, rect.y), res->width * 4) != 0)
        return GPU_ERR_OUT_OF_MEMORY;
    gpu->scanout = rect;
    gpu->scanout_id = id;
    return GPU_OK;
}

static int gpu_control(HvVirtio *v, const HvVirtqElem *elem) {
    HvGpu *gpu = v->dev;
    GpuHeader request;
    if (hv_virtq_read(v, elem, 0, &request, sizeof request) != sizeof request) return 0;
#if HV_WDDM
    if (uses_3d(gpu) && request.type != GPU_GET_DISPLAY_INFO && request.type != GPU_GET_EDID)
        return hv3_control(gpu->renderer, elem);
#endif
    union {
        GpuHeader header;
        struct {
            GpuHeader header;
            struct { GpuRect rect; uint32_t enabled, flags; } heads[16];
        } display;
        struct { GpuHeader header; uint32_t size, padding; uint8_t bytes[1024]; } edid;
    } response = {0};
    response.header.type = GPU_ERR_PARAMETER;
    response.header.flags = request.flags & GPU_FLAG_FENCE;
    if ((v->driver_features & (1u << 4)) && (request.flags & GPU_FLAG_RING)) {
        response.header.flags |= GPU_FLAG_RING;
        response.header.ring = request.ring & 255;
    }
    response.header.fence = request.fence;
    response.header.context = request.context;
    uint32_t response_size = sizeof(GpuHeader);
    const uint32_t off = sizeof request;

    switch (request.type) {
    case GPU_GET_DISPLAY_INFO:
        response.header.type = GPU_DISPLAY_INFO;
        response.display.heads[0].enabled = 1;
        response.display.heads[0].rect.width = gpu->mode ? gpu->mode>>16 : GPU_DEFAULT_WIDTH;
        response.display.heads[0].rect.height = gpu->mode ? gpu->mode&65535 : GPU_DEFAULT_HEIGHT;
        response_size = sizeof response.display;
        break;
    case GPU_GET_EDID: {
        uint32_t head[2];
        if (hv_virtq_read(v, elem, off, head, sizeof head) != sizeof head) break;
        if (head[0] != 0) {
            response.header.type = GPU_ERR_SCANOUT;
            break;
        }
        response.header.type = GPU_EDID;
        response.edid.size = sizeof gpu->edid;
        memcpy(response.edid.bytes, gpu->edid, sizeof gpu->edid);
        response_size = sizeof response.edid;
        break;
    }
    case GPU_CREATE_2D: {
        uint32_t args[4];
        if (hv_virtq_read(v, elem, off, args, sizeof args) == sizeof args)
            response.header.type = create_resource(gpu, args[0], args[1], args[2], args[3]);
        break;
    }
    case GPU_SET_SCANOUT: case GPU_FLUSH: {
        struct { GpuRect rect; uint32_t first, second; } args;
        if (hv_virtq_read(v, elem, off, &args, sizeof args) != sizeof args) break;
        if (request.type == GPU_SET_SCANOUT) {
            response.header.type = set_scanout(gpu, args.first, args.second, args.rect);
        } else {
            GpuResource *res = find_resource(gpu, args.first);
            response.header.type = res ? flush(gpu, res, args.rect) : GPU_ERR_RESOURCE;
        }
        break;
    }
    case GPU_TRANSFER: {
        struct { GpuRect rect; uint64_t offset; uint32_t id, padding; } args;
        if (hv_virtq_read(v, elem, off, &args, sizeof args) != sizeof args) break;
        GpuResource *res = find_resource(gpu, args.id);
        response.header.type = res ? transfer(res, args.rect, args.offset) : GPU_ERR_RESOURCE;
        break;
    }
    case GPU_UNREF: case GPU_ATTACH_BACKING: case GPU_DETACH_BACKING: {
        uint32_t args[2];
        if (hv_virtq_read(v, elem, off, args, sizeof args) != sizeof args) break;
        GpuResource *res = find_resource(gpu, args[0]);
        if (!res) {
            response.header.type = GPU_ERR_RESOURCE;
        } else if (request.type == GPU_ATTACH_BACKING) {
            response.header.type = attach_backing(v, elem, res, args[1]);
        } else {
            if (request.type == GPU_UNREF) {
                free_resource(gpu, res);
            } else {
                free(res->backing);
                res->backing = NULL;
                res->backing_count = res->backing_size = 0;
            }
            response.header.type = GPU_OK;
        }
        break;
    }
    default:
        response.header.type = GPU_ERR_UNSPEC;
        break;
    }
    return hv_virtq_write(v, elem, 0, &response, response_size);
}

static void gpu_cursor(HvVirtio *v, const HvVirtqElem *elem) {
    HvGpu *gpu = v->dev;
    struct {
        GpuHeader header;
        uint32_t scanout, x, y, padding;
        uint32_t resource, hot_x, hot_y, padding2;
    } cursor;
    if (hv_virtq_read(v, elem, 0, &cursor, sizeof cursor) != sizeof cursor || cursor.scanout != 0) return;
#if HV_WDDM
    if (uses_3d(gpu)) {
        if (hv3_egl_bind(gpu->renderer) == 0) {
            hv3_cursor(gpu->renderer, (const uint8_t *)&cursor, sizeof cursor);
            hv3_egl_unbind(gpu->renderer);
        }
        return;
    }
#endif
    if (cursor.header.type == GPU_MOVE_CURSOR) {
        hv_fb_display_move_cursor(gpu->display, cursor.x, cursor.y);
    } else if (cursor.header.type == GPU_UPDATE_CURSOR) {
        GpuResource *res = find_resource(gpu, cursor.resource);
        if (cursor.resource && (!res || res->width != HV_DISPLAY_CURSOR_SIZE ||
                                 res->height != HV_DISPLAY_CURSOR_SIZE ||
                                 cursor.hot_x >= res->width || cursor.hot_y >= res->height)) return;
        hv_fb_display_set_cursor(gpu->display, cursor.x, cursor.y, cursor.hot_x, cursor.hot_y,
                                 res ? res->pixels : NULL);
    }
}

static void gpu_notify(HvVirtio *v, int queue) {
    HvVirtqElem elem;
    unsigned completed = 0;
    for (unsigned taken = 0; taken < v->q[queue].size; ++taken) {
        int result = hv_virtq_pop(v, queue, &elem);
        if (!result) break;
        int written = result > 0 && queue == 0 ? gpu_control(v, &elem) : 0;
        if (written < 0) continue; /* fence owns this descriptor until hv3_poll */
        if (result > 0 && queue == 1) gpu_cursor(v, &elem);
        hv_virtq_push(v, queue, &elem, written);
        completed++;
    }
#if HV_WDDM
    HvGpu *gpu = v->dev;
    if (gpu->renderer) publish_stats(gpu);
#endif
    if (completed) hv_virtio_queue_interrupt(v, queue);
}

HvVirtio *hv_virtio_gpu_create(HvMachine *m, HvPcie *bus, HvFbDisplay *display) {
    HvGpu *gpu = calloc(1, sizeof *gpu);
    if (!gpu) return NULL;
    HvVirtio *virtio = &gpu->virtio;
    hv_virtio_init(virtio, m, 16, 0x038000, 2, GPU_FEATURE_EDID);
    hv_virtio_enable_msix(virtio);
    virtio->dev = gpu;
    virtio->notify = gpu_notify;
    virtio->on_reset = gpu_reset;
    virtio->config_len = 16;
    virtio->config[8] = 1; /* num_scanouts */
    gpu->display = display;
    gpu->preferred_hz=60;
    make_edid(gpu->edid,60,0);
#if HV_WDDM
    const char *enable = getenv("HV_WINDOWS_3D");
    if (enable && !strcmp(enable, "1")) {
        gpu->renderer = hv3_start(virtio, display);
        uint32_t count = gpu->renderer ? gpu->renderer->ncaps : 0;
        int status = 0, shadow = 0;
        for (uint32_t i = 0; count <= H3_CAPSETS && i < count; ++i) {
            uint32_t cap = gpu->renderer->caps[i].id;
            if (cap == 1 || cap == 2) shadow = 1; /* VirGL shadow presentation context */
            if (cap == 7) status |= 1; /* Neptune */
            if (cap == 4) status |= 2; /* Venus */
        }
        if (!shadow || !(status & 1)) {
            /* The 2D and 3D WDDM drivers share a PCI hardware ID. Omitting
               the device prevents selecting an incompatible installed driver. */
            hv_virtio_gpu_stop(virtio);
            __atomic_store_n(&gpu->status, -1, __ATOMIC_RELEASE);
            return virtio;
        }
        /* Match the specific signed viogpu3d INF. The legacy framebuffer
           keeps its original subsystem ID and remains independently usable. */
        virtio->pci.config[0x2c] = 0xf4;
        virtio->pci.config[0x2d] = 0x1a;
        virtio->pci.config[0x2e] = 0x00;
        virtio->pci.config[0x2f] = 0x11;
        hv3_add_shm(virtio);
        memcpy(virtio->config + 12, &count, sizeof count);
        virtio->features |= GPU_FEATURE_3D;
        const char *refresh = getenv("HV_WINDOWS_3D_HZ");
        if (refresh && !strcmp(refresh, "120")) gpu->preferred_hz=120;
        gpu->mode=__atomic_load_n(&desired_mode,__ATOMIC_ACQUIRE);
        virtio->config_write=clear_display_event;
        make_edid(gpu->edid,gpu->preferred_hz,gpu->mode);
        __atomic_store_n(&gpu->status, status, __ATOMIC_RELEASE);
    }
#endif
    if (hv_pcie_attach(bus, &virtio->pci) < 0) {
        hv_virtio_gpu_stop(virtio);
        free(gpu);
        return NULL;
    }
    return virtio;
}
