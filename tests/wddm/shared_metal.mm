// SPDX-License-Identifier: GPL-2.0-or-later
// Several Windows clients draw to and read from one mapping of a surface.
// Each has its own no-copy buffer and linear texture over the same pages, and
// they come and go in any order. Needs a Mac with a Metal GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../../scripts/dxmt_shared_map.inc"

#define check(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { W = 1920, H = 1080, STRIDE = W * 4 };
static id<MTLDevice> device;
static bool renders;

struct Client {
    void *base;
    size_t size;
    id<MTLBuffer> buffer;
    id<MTLTexture> texture;
    id<MTLCommandQueue> queue;
};

static Client open_surface(int fd, size_t size) {
    Client c = {};
    const size_t page = (size_t)getpagesize();
    c.size = (size + page - 1) & ~(page - 1);
    c.base = dxmt_shared_map(fd, 0, c.size);
    check(c.base != MAP_FAILED);
    c.buffer = [device newBufferWithBytesNoCopy:c.base length:c.size
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                    deallocator:^(void *p, NSUInteger n) { dxmt_shared_unmap(p, n); }];
    check(c.buffer);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:W height:H mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    // Only Apple GPUs draw to linear textures. Others write them with a copy.
    renders = [device supportsFamily:MTLGPUFamilyApple1];
    d.usage = MTLTextureUsageShaderRead | (renders ? MTLTextureUsageRenderTarget : 0);
    c.texture = [c.buffer newTextureWithDescriptor:d offset:0 bytesPerRow:STRIDE];
    check(c.texture);
    c.queue = [device newCommandQueue];
    return c;
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) NSLog(@"%@", cb.error);
    check(cb.status == MTLCommandBufferStatusCompleted);
}

static void draw(Client &c, double level) {
    id<MTLCommandBuffer> cb = [c.queue commandBuffer];
    if (!renders) {
        id<MTLBuffer> in = [device newBufferWithLength:STRIDE * H options:MTLResourceStorageModeShared];
        uint32_t *px = (uint32_t *)in.contents;
        for (size_t i = 0; i < (size_t)W * H; i++) px[i] = 0xff000000u | (uint32_t)level * 0x010101u;
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:in sourceOffset:0 sourceBytesPerRow:STRIDE sourceBytesPerImage:STRIDE * H
               sourceSize:MTLSizeMake(W, H, 1) toTexture:c.texture destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        finish(cb);
        return;
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = c.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(level / 255, level / 255, level / 255, 1);
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    finish(cb);
}

static void expect(Client &c, uint32_t level) {
    id<MTLBuffer> out = [device newBufferWithLength:STRIDE * H options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [c.queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:c.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(W, H, 1) toBuffer:out destinationOffset:0
        destinationBytesPerRow:STRIDE destinationBytesPerImage:STRIDE * H];
    [b endEncoding];
    finish(cb);
    const uint32_t want = 0xff000000u | level * 0x010101u;
    const uint32_t *gpu = (const uint32_t *)out.contents, *cpu = (const uint32_t *)c.base;
    for (size_t i = 0; i < (size_t)W * H; i++) check(gpu[i] == want && cpu[i] == want);
}

int main() {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        if (!device) { puts("shared surfaces: no Metal device here, skipped"); return 77; }
        printf("%s\n", device.name.UTF8String);
        const size_t size = STRIDE * H;
        uint32_t level = 1;
        for (int round = 0; round < 12; round++) @autoreleasepool {
            char name[] = "/tmp/shared-metal-XXXXXX";
            int fd = mkstemp(name);
            check(fd >= 0 && !unlink(name) && !ftruncate(fd, (off_t)((size + 65535) & ~65535ull)));
            Client producer = open_surface(fd, size), first = open_surface(fd, size), second = open_surface(fd, size);
            check(producer.base == first.base && first.base == second.base);
            for (int i = 0; i < 4; i++, level = level % 250 + 1) {
                draw(producer, level);
                expect(first, level);
                expect(second, level);
            }
            // The producer closes its window first. Its pages must stay on the
            // GPU for the others, and a new client must find them as well.
            @autoreleasepool { producer = (Client){}; }
            expect(first, level == 1 ? 250 : level - 1);
            draw(first, level);
            expect(second, level);
            @autoreleasepool { first = (Client){}; }
            Client late = open_surface(fd, size);
            check(late.base == second.base);
            expect(late, level);
            draw(late, level % 250 + 1);
            level = level % 250 + 1;
            expect(second, level);
            level = level % 250 + 1;
            close(fd);
        }
        uint64_t s[4] = {1, 1, 1, 1};
        for (int i = 0; i < 100 && s[0]; i++, usleep(20000)) @autoreleasepool { dxmt_shared_stats(s); }
        check(!s[0] && !s[1] && !s[2]);
        puts("shared surfaces: one mapping, exact pixels for every client, all released");
        puts(renders ? "written by render passes" : "written by GPU copies");
    }
}
