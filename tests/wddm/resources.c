// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise the production VirtIO resource, backing, transfer and mapping
   handlers. Only the GPU, aperture and guest DMA notifications are mocked. */
#include "gpu3d.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PA = 0x100000, CTX = 17, ID = 9, PAGE = 4096 };
static HvMachine machine;
static HvVirtio v;
static Hv3 gpu;
static _Alignas(PAGE) uint8_t ram[4 * PAGE], storage[2 * PAGE];
static uint8_t reply[16];
static uint8_t raw[256], *const cmd = raw + 1; /* deliberately unaligned */
static unsigned checks, creates, drops, transfers, detaches, invalidations;
static unsigned fail_create, fail_attach, fail_transfer, fail_map;
static uint32_t aperture, active_map, length;
static uint64_t dma_pa[8], dma_len[8];
static struct iovec *attached;
static unsigned segments;

#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static void u32(unsigned off, uint32_t n) { memcpy(cmd + off, &n, 4); }
static void u64(unsigned off, uint64_t n) { memcpy(cmd + off, &n, 8); }
static void begin(uint32_t op, uint32_t ctx, uint32_t id) {
    memset(raw, 0, sizeof raw);
    u32(0, op);
    u32(16, ctx);
    u32(24, id);
}
static uint32_t run(uint32_t size) {
    uint32_t op, status;
    memcpy(&op, cmd, 4);
    CHECK(size < sizeof raw);
    memset(reply, 0xab, sizeof reply);
    length = sizeof reply;
    if (op == 0x10c || op == 0x208 || op == 0x209)
        status = hv3_blob_cmd(&gpu, cmd, size, reply, &length);
    else if (op == 0x105 || op == 0x205 || op == 0x206)
        status = hv3_transfer_cmd(&gpu, cmd, size, reply, &length);
    else
        status = hv3_resource_cmd(&gpu, cmd, size, reply, &length);
    CHECK(length == (status == H3_MAP ? 8u : 0u));
    for (unsigned i = length; i < sizeof reply; ++i) CHECK(reply[i] == 0xab);
    return status;
}

Hv3Context *hv3_context(Hv3 *g, uint32_t id) { return id == CTX ? g->contexts : NULL; }
void hv3_clear_scanout(Hv3 *g) { g->scanout_id = 0; }
void hv3_forget_view(Hv3 *g,uint32_t id) { CHECK(g && id); }
void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t bytes) {
    CHECK(m == &machine && invalidations < 8);
    dma_pa[invalidations] = pa;
    dma_len[invalidations++] = bytes;
}
int hv3_aperture_map(Hv3 *g, uint32_t id, uint64_t off, void *ptr, uint64_t bytes) {
    CHECK(g == &gpu && id == active_map && !aperture && off == PAGE);
    CHECK(ptr == storage && bytes == PAGE);
    if (fail_map == 2) return -1;
    aperture = id;
    return 0;
}
void hv3_aperture_unmap(Hv3 *g, uint32_t id) {
    CHECK(g == &gpu && aperture == id && active_map == id);
    aperture = 0;
}
static int map(uint32_t id, void **ptr, uint64_t *bytes) {
    CHECK(!active_map);
    active_map = id;
    *ptr = storage;
    *bytes = fail_map == 1 ? PAGE - 1 : sizeof storage;
    return 0;
}
static int unmap(uint32_t id) {
    CHECK(!aperture && active_map == id);
    active_map = 0;
    return 0;
}
static int map_info(uint32_t id, uint32_t *info) {
    CHECK(id == ID);
    *info = VIRGL_RENDERER_MAP_CACHE_CACHED;
    return 0;
}
static int attach(int id, struct iovec *iov, int n) {
    CHECK(!attached && id == ID && iov && n == 2);
    if (fail_attach) return -ENOMEM;
    attached = iov;
    segments = n;
    return 0;
}
static void detach(int id, struct iovec **iov, int *n) {
    CHECK(id == ID && attached && attached[0].iov_base == ram + 2*PAGE);
    *iov = attached;
    *n = segments;
    attached = NULL;
    segments = 0;
    detaches++;
}
static void drop(uint32_t id) {
    CHECK(!attached && !active_map && !aperture && gpu.scanout_id != id);
    drops++;
}
static int create(struct virgl_renderer_resource_create_args *a, struct iovec *iov, uint32_t n) {
    CHECK(!iov && !n && a->width == 4 && a->height == 4 && a->format == 1);
    CHECK(a->depth == 1 && a->target == 2 && a->array_size == 1);
    if (fail_create) return ENOMEM;
    creates++;
    return 0;
}
static int blob(const struct virgl_renderer_resource_create_blob_args *a) {
    CHECK(a->res_handle == ID && a->size == PAGE);
    if (fail_create) return ENOMEM;
    if (a->blob_mem == VIRGL_RENDERER_BLOB_MEM_HOST3D) {
        CHECK(!a->iovecs && !a->num_iovs && a->ctx_id == CTX);
        CHECK(a->blob_id == 0x10100000dull && a->blob_flags == 1);
    } else {
        CHECK(a->blob_mem == VIRGL_RENDERER_BLOB_MEM_GUEST);
        CHECK(!attach(a->res_handle, (struct iovec *)a->iovecs, a->num_iovs));
    }
    creates++;
    return 0;
}

struct virgl_box { uint32_t x,y,z,w,h,d; };
static int transfer(uint32_t id, uint32_t ctx, int level, uint32_t pitch, uint32_t layer,
                    struct virgl_box *b, uint64_t off, struct iovec *iov, int n, int read) {
    CHECK(id == ID && !level && !layer && iov == attached && n == 2);
    CHECK(b->w == 4 && b->h == 4 && !b->x && !b->y && !b->z && b->d == 1);
    CHECK(!off && ((!ctx && !pitch) || (ctx == CTX && pitch == 16)));
    CHECK(iov[0].iov_len == 20 && iov[1].iov_len == 44);
    size_t pos = 0;
    for (int i = 0; i < n; ++i) {
        if (read) memcpy(iov[i].iov_base, storage + pos, iov[i].iov_len);
        else memcpy(storage + pos, iov[i].iov_base, iov[i].iov_len);
        pos += iov[i].iov_len;
    }
    ++transfers;
    return fail_transfer ? -EIO : 0;
}
static int from_host(uint32_t id, uint32_t c, uint32_t l, uint32_t s, uint32_t y,
                     struct virgl_box *b, uint64_t o, struct iovec *iov, int n) {
    return transfer(id,c,l,s,y,b,o,iov,n,1);
}
static int to_host(uint32_t id, uint32_t c, int l, uint32_t s, uint32_t y,
                   struct virgl_box *b, uint64_t o, struct iovec *iov, unsigned n) {
    return transfer(id,c,l,s,y,b,o,iov,(int)n,0);
}

static void entries(unsigned at, unsigned a, unsigned b) {
    u64(at, PA+2*PAGE); u32(at+8, a);
    u64(at+16, PA+16); u32(at+24, b);
}
static void textures(void) {
    begin(0x101,0,ID);
    u32(28,1); u32(32,4); u32(36,4);
    for (unsigned i=0;i<40;++i) CHECK(run(i) != H3_OK);
    fail_create=1;
    CHECK(run(40)==H3_NOMEM && !hv3_resource(&gpu,ID));
    fail_create=0;
    CHECK(run(40)==H3_OK && run(40)==H3_RES && creates==1);
    u32(24,ID+H3_MAX_RES);
    CHECK(run(40)==H3_OK);
    begin(0x106,0,ID); u32(28,2);
    entries(32,20,44);
    CHECK(run(63)==H3_PARAM);
    machine.main_ram->readonly=1;
    CHECK(run(64)==H3_PARAM);
    machine.main_ram->readonly=0;
    u64(48, PA+sizeof ram-43);
    CHECK(run(64)==H3_PARAM);
    u64(48, UINT64_MAX-4);
    CHECK(run(64)==H3_PARAM && gpu.backing_bytes==0);
    entries(32,20,44);
    fail_attach=1;
    CHECK(run(64)==H3_NOMEM && gpu.backing_bytes==0);
    fail_attach=0;
    CHECK(run(64)==H3_OK && run(64)==H3_PARAM && gpu.backing_bytes==64);
    for(unsigned i=0;i<64;i++) ram[i<20?2*PAGE+i:16+i-20]=(uint8_t)(i*13);
    begin(0x105,0,0); u32(32,4); u32(36,4); u32(48,ID);
    CHECK(run(56)==H3_OK && transfers==1 && !invalidations);
    for(unsigned i=0;i<64;i++) CHECK(storage[i]==(uint8_t)(i*13));
    u64(40,1);
    CHECK(run(56)==H3_PARAM);
    u64(40,0);u32(24,1);
    CHECK(run(56)==H3_PARAM);
    begin(0x107,0,ID);CHECK(run(32)==H3_OK && !gpu.backing_bytes && detaches==1);
    CHECK(run(32)==H3_PARAM);
    begin(0x102,0,ID);CHECK(run(32)==H3_OK && run(32)==H3_RES);
    CHECK(hv3_resource(&gpu,ID+H3_MAX_RES));
    u32(24,ID+H3_MAX_RES);CHECK(run(32)==H3_OK);

    begin(0x204,0,ID);u32(28,2);u32(32,1);u32(36,VIRGL_RES_BIND_RENDER_TARGET);
    u32(40,4);u32(44,4);u32(48,1);u32(52,1);
    CHECK(run(71)==H3_PARAM && run(72)==H3_OK);
    begin(0x106,0,ID);u32(28,2);entries(32,20,44);CHECK(run(64)==H3_OK);
    begin(0x205,CTX,0);u32(36,4);u32(40,4);u32(44,1);u32(56,ID);u32(64,16);
    CHECK(run(72)==H3_OK && transfers==2);
    u32(0,0x206);u32(16,CTX+1);CHECK(run(72)==H3_CTX);
    u32(16,CTX);u32(64,12);CHECK(run(72)==H3_PARAM);
    u32(64,16);u32(44,2);CHECK(run(72)==H3_PARAM && transfers==2);
    u32(44,1);
    memset(storage,0x5e,64);
    CHECK(run(72)==H3_OK && invalidations==2);
    CHECK(dma_pa[0]==PA+2*PAGE && dma_len[0]==20 && dma_pa[1]==PA+16 && dma_len[1]==44);
    for(unsigned i=0;i<sizeof ram;i++)
        CHECK(ram[i]==((i>=2*PAGE && i<2*PAGE+20)||(i>=16 && i<60)?0x5e:0));
    fail_transfer=1;
    CHECK(run(72)==H3_ERR && invalidations==4);
    fail_transfer=0;
    gpu.scanout_id=ID;
    begin(0x102,0,ID);
    CHECK(run(32)==H3_OK && !gpu.scanout_id && !gpu.backing_bytes && detaches==2);
}

static void blobs(void) {
    begin(0x10c,0,ID); u32(28,1);u32(36,2);u64(48,PAGE);
    entries(56,1024,1024);
    CHECK(run(88)==H3_PARAM && !hv3_resource(&gpu,ID) && !gpu.backing_bytes);
    entries(56,1024,3072);
    fail_create=1;
    CHECK(run(88)==H3_NOMEM && !hv3_resource(&gpu,ID) && !gpu.backing_bytes);
    fail_create=0;
    CHECK(run(88)==H3_OK && gpu.backing_bytes==PAGE);
    begin(0x102,0,ID);CHECK(run(32)==H3_OK && detaches==3 && gpu.backing_bytes==0);

    begin(0x10c,CTX,ID);u32(28,2);u32(32,9);u64(40,0x10100000dull);u64(48,PAGE);
    for(unsigned i=0;i<56;i++)CHECK(run(i)!=H3_OK);
    u32(16,CTX+1);CHECK(run(56)==H3_CTX);
    u32(16,CTX);CHECK(run(56)==H3_OK && run(56)==H3_RES);
    begin(0x208,0,ID);
    u64(32,1);CHECK(run(40)==H3_PARAM);
    u64(32,H3_BAR_SIZE);CHECK(run(40)==H3_PARAM);
    u64(32,PAGE);
    for(fail_map=1;fail_map<=2;fail_map++)CHECK(run(40)==H3_ERR && !active_map && !aperture);
    fail_map=0;
    CHECK(run(40)==H3_MAP && aperture==ID && reply[0]==VIRGL_RENDERER_MAP_CACHE_CACHED);
    for(unsigned i=1;i<8;i++)CHECK(!reply[i]);
    CHECK(run(40)==H3_PARAM);
    begin(0x209,0,ID);CHECK(run(32)==H3_OK && !active_map && !aperture);
    begin(0x208,0,ID);u64(32,PAGE);CHECK(run(40)==H3_MAP);
    begin(0x102,0,ID);CHECK(run(32)==H3_OK && !active_map && !aperture);
    CHECK(creates==drops && !gpu.backing_bytes && !hv3_resource(&gpu,ID));
}

int main(void) {
    machine.main_ram = &machine.ram[0];
    *machine.main_ram = (HvRam){.host=ram,.size=sizeof ram,.pa=PA};
    v.m=&machine;
    gpu.v=&v;
    gpu.api=(Hv3API){.resource_create=create,.resource_unref=drop,
        .resource_attach_iov=attach,.resource_detach_iov=detach,
        .resource_create_blob=blob,.resource_map=map,.resource_unmap=unmap,
        .resource_get_map_info=map_info,.transfer_read_iov=from_host,.transfer_write_iov=to_host};
    textures();
    blobs();
    printf("WDDM resource replay: %u checks, %u resources, %u transfers passed\n", checks,creates,transfers);
    return 0;
}
