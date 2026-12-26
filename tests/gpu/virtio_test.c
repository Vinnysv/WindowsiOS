// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise the production VirtIO GPU command decoder and framebuffer on
   Linux. Only the guest RAM mappings are synthetic. The reference below
   reads one byte at a time from the original, unmerged descriptor list. */
#include <stdio.h>
#include "virtio_gpu.c"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "VirtIO display check failed at line %d: %s\n", __LINE__, #expr); \
    exit(1); \
} } while (0)

enum { W = 128, H = 128, SIZE = W * H * 4, HALF = SIZE / 2, DATA = 0x100000,
       CMD = 0x200000, REPLY = CMD + 140000, IMAGE = 7 };
typedef struct { uint64_t address; uint32_t length, pad; } Entry;
typedef struct {
    GpuHeader header;
    union {
        struct { uint32_t id, count; Entry entries[GPU_MAX_BACKING_ENTRIES]; } attach;
        struct { GpuRect rect; uint64_t offset; uint32_t id, pad; } copy;
        struct { GpuRect rect; uint32_t a, b; } area;
    };
} Command;
static HvMachine machine;
static HvGpu gpu;
static HvFbDisplay fb = {.mu = PTHREAD_MUTEX_INITIALIZER};
static uint8_t bytes[SIZE], queue[REPLY - CMD + sizeof(GpuHeader)];
static uint8_t expected[SIZE], display[SIZE];
static uint32_t mapping[SIZE], seed = 17;
static Command cmd;
static unsigned transfers, flushes;
static const GpuRect whole = {0,0,W,H}, crop = {9,5,W-26,H-19};

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) {
    for (int i = 0; i < m->nram; ++i)
        if (pa - m->ram[i].pa < m->ram[i].size) return &m->ram[i];
    return NULL;
}

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t length) {
    HvRam *r = hv_ram_lookup(m,pa);
    if (!r || length > r->size - (pa - r->pa)) return NULL;
    return r->host + (pa - r->pa);
}

static uint32_t rnd(void) {
    seed = seed * 1664525u + 1013904223u;
    return seed;
}

static unsigned submit(uint32_t type, uint32_t length) {
    CHECK(length >= 32 && length <= sizeof(cmd));
    cmd.header = (GpuHeader){.type=type, .flags=GPU_FLAG_FENCE, .fence=rnd(), .context=41};
    memcpy(queue, &cmd, length);
    uint32_t cut = 1 + rnd() % (length-1);
    HvVirtqElem elem = {.nseg=4, .seg={
        {CMD,cut,0}, {CMD+cut,length-cut,0}, {REPLY,9,1}, {REPLY+9,sizeof(GpuHeader)-9,1}
    }};
    CHECK(gpu_control(&gpu.virtio, &elem) == sizeof(GpuHeader));
    GpuHeader result;
    memcpy(&result, queue + (REPLY - CMD), sizeof result);
    CHECK(result.flags == GPU_FLAG_FENCE && result.fence == cmd.header.fence && result.context == 41);
    return result.type;
}

static void verify_display(void) {
    CHECK(fb.scanout_width == crop.width && fb.scanout_height == crop.height);
    CHECK(!memcmp(fb.scanout, display, crop.width * crop.height * 4));
}

static void copy_region(GpuResource *resource, GpuRect r, uint64_t offset, int valid) {
    uint64_t generation = fb.scanout_generation;
    cmd.copy.rect = r;
    cmd.copy.id = IMAGE;
    cmd.copy.offset = offset;
    CHECK(submit(GPU_TRANSFER,56) == (valid ? GPU_OK : GPU_ERR_PARAMETER));
    if (valid) {
        for (unsigned y=0; y<r.height; y++)
            for (unsigned b=0; b<r.width*4; b++)
                expected[((r.y+y)*W+r.x)*4+b] = bytes[mapping[offset+y*W*4+b]];
    }
    CHECK(!memcmp(resource->pixels, expected, SIZE));
    CHECK(generation == fb.scanout_generation);
    verify_display();
    ++transfers;
}

static void flush_region(GpuRect r) {
    uint64_t generation = fb.scanout_generation;
    cmd.area.rect=r;
    cmd.area.a=IMAGE;
    cmd.area.b=0;
    CHECK(submit(GPU_FLUSH,48) == GPU_OK);
    int any = 0;
    for (unsigned y=0; y<crop.height; ++y) {
        for (unsigned x=0; x<crop.width; ++x) {
            unsigned rx=x+crop.x, ry=y+crop.y;
            if (rx < r.x || rx >= r.x+r.width || ry < r.y || ry >= r.y+r.height) continue;
            memcpy(display + 4*(y*crop.width+x), expected + 4*(ry*W+rx), 4);
            any=1;
        }
    }
    CHECK(fb.scanout_generation == generation + any);
    verify_display();
    ++flushes;
}

static void invalid_attach(GpuResource *resource) {
    cmd.attach.id=IMAGE;
    cmd.attach.count=1;
    Entry invalid[] = {
        {DATA,0,0}, {DATA+HALF-1,2,0}, {DATA+SIZE,128,0}, {UINT64_MAX-2,4,0},
        {DATA,HALF,0}, {DATA,GPU_RESOURCE_BUDGET+1,0}
    };
    for (unsigned i=0; i<sizeof(invalid)/sizeof(invalid[0]); i++) {
        cmd.attach.entries[0]=invalid[i];
        CHECK(submit(GPU_ATTACH_BACKING,48)==GPU_ERR_PARAMETER);
        CHECK(!resource->backing && !resource->backing_count);
    }
    cmd.attach.entries[0]=(Entry){DATA,HALF,0};
    cmd.attach.count=2;
    CHECK(submit(GPU_ATTACH_BACKING,63)==GPU_ERR_PARAMETER);
    cmd.attach.count=GPU_MAX_BACKING_ENTRIES+1;
    CHECK(submit(GPU_ATTACH_BACKING,32)==GPU_ERR_PARAMETER);
    CHECK(!resource->backing);
}

static void exercise(unsigned layout) {
    CHECK(create_resource(&gpu,IMAGE,GPU_FORMAT_BGRA,W,H)==GPU_OK);
    GpuResource *resource=find_resource(&gpu,IMAGE);
    CHECK(resource);
    machine.ram[0].readonly = layout==1;
    invalid_attach(resource);
    unsigned count=0, readonly_count=0;
    if (layout < 2) {
        /* Addresses straddle adjacent allocations in one contiguous host
           array. Coalescing still has to stop at the HvRam boundary. */
        for (unsigned sum=0;sum<SIZE;) {
            unsigned length=1+rnd()%311, cap=HALF-sum%HALF;
            if (length>cap) length=cap;
            cmd.attach.entries[count++]=(Entry){DATA+sum,length,0};
            sum+=length;
            if (sum==HALF) readonly_count=count;
        }
    } else {
        /* Four-byte pixels span arbitrary descriptor cuts.
           Each pair shuffles two subranges of one 16-byte slice. */
        for (unsigned i=0;i<SIZE/16;i++) {
            unsigned p=((i*701+43)%(SIZE/16))*16, split=1+rnd()%15;
            cmd.attach.entries[count++]=(Entry){DATA+p+split,16-split,0};
            cmd.attach.entries[count++]=(Entry){DATA+p,split,0};
        }
    }
    unsigned pos=0;
    for (unsigned i=0;i<count;i++) {
        Entry e=cmd.attach.entries[i];
        for (unsigned b=0;b<e.length;b++) mapping[pos++]=(uint32_t)(e.address-DATA)+b;
    }
    CHECK(pos==SIZE);
    cmd.attach.id=IMAGE;
    cmd.attach.count=count;
    CHECK(submit(GPU_ATTACH_BACKING,32+16*count)==GPU_OK);
    CHECK(resource->backing_count == (layout==0 ? 2 : layout==1 ? readonly_count+1 : count));
    CHECK(submit(GPU_ATTACH_BACKING,32+16*count)==GPU_ERR_PARAMETER);
    memset(expected,0,SIZE);
    memset(display,0,SIZE);
    cmd.area.rect=crop;
    cmd.area.a=0; cmd.area.b=IMAGE;
    CHECK(submit(GPU_SET_SCANOUT,48)==GPU_OK);
    for (unsigned i=0;i<SIZE;i++) bytes[i]=(uint8_t)(rnd()>>24);
    copy_region(resource,whole,0,1);
    flush_region(whole);
    flush_region((GpuRect){0,0,2,2});
    copy_region(resource,whole,1,0);
    copy_region(resource,(GpuRect){0,0,1,1},UINT64_MAX,0);
    copy_region(resource,(GpuRect){0,H-1,W,2},0,0);
    copy_region(resource,(GpuRect){0,0,0,1},0,0);
    for(unsigned i=0;i<384;i++){
        for(unsigned j=0;j<256;j++) bytes[(rnd()>>8)%SIZE]^=0x5b;
        unsigned w= i%7==0 ? W : 1+(rnd()>>8)%W;
        unsigned h= i%11==0 ? H : 1+(rnd()>>8)%H;
        GpuRect r={(rnd()>>8)%(W-w+1),(rnd()>>8)%(H-h+1),w,h};
        unsigned max_off=SIZE-4*((h-1)*W+w);
        unsigned off=i%3 ? rnd()%(max_off+1) : max_off;
        copy_region(resource,r,off,1);
        flush_region(i%5 ? r : whole);
    }
    gpu_reset(&gpu.virtio);
    CHECK(!gpu.allocated && !fb.scanout && !find_resource(&gpu,IMAGE));
}

int main(void) {
    machine.nram=3;
    machine.ram[0]=(HvRam){.pa=DATA,.size=HALF,.host=bytes};
    machine.ram[1]=(HvRam){.pa=DATA+HALF,.size=HALF,.host=bytes+HALF};
    machine.ram[2]=(HvRam){.pa=CMD,.size=sizeof(queue),.host=queue};
    gpu.virtio.m=&machine;gpu.virtio.dev=&gpu;gpu.display=&fb;
    for(unsigned i=0;i<3;i++) exercise(i);
    pthread_mutex_destroy(&fb.mu);
    printf("VirtIO 2D: %u transfers and %u cropped flushes matched the byte reference\n",
           transfers,flushes);
    return 0;
}
