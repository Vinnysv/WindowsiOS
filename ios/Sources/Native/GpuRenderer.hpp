// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "gpu_link.h"
#include "gpu_preview.h"

// A renderer belongs to exactly one connection. GpuLink validates the full
// request, including resource kinds, lengths, ranges and total work, before
// calling execute. No guest addresses or guest-provided programs enter Metal.
class GLRenderer final {
    struct Slot {
        id<MTLBuffer> input = nil;
        id<MTLBuffer> output = nil;
        id<MTLTexture> image = nil;
        unsigned count = 0;
    };
    struct Failure { uint32_t status; };
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> flat = nil, world = nil;
    id<MTLDepthStencilState> depth = nil;
    id<MTLComputePipelineState> kernel = nil;
    id<MTLTexture> color = nil, z = nil;
    id<MTLBuffer> staging = nil;
    Slot slots[GLINK_SLOTS];
    bool published = false;

    static void require(bool condition, uint32_t status = GL_RESOURCE) {
        if (!condition) throw Failure{status};
    }

    template<class T> static T take(const uint8_t *&bytes) {
        T value;
        std::memcpy(&value, bytes, sizeof value);
        bytes += sizeof value;
        return value;
    }

    id<MTLTexture> texture(NSUInteger w, NSUInteger h, MTLPixelFormat fmt) {
        auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                    width:w height:h mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        if (fmt == MTLPixelFormatDepth32Float) d.usage = MTLTextureUsageRenderTarget;
        else if (fmt == MTLPixelFormatRGBA8Unorm) d.usage = MTLTextureUsageShaderRead;
        else d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        auto result = [device newTextureWithDescriptor:d];
        require(result != nil);
        return result;
    }

    id<MTLCommandBuffer> begin() {
        // Default Metal command buffers retain the resources they reference.
        // A timeout may destroy the connection while GPU work is still live.
        auto b = [queue commandBuffer];
        require(b != nil, GL_FAILED);
        return b;
    }

    static void finish(id<MTLCommandBuffer> b, GLReply *reply) {
        // One fence per batch, never one per draw. The block must not capture
        // a pointer to the renderer, reply or guest data on the socket thread.
        dispatch_semaphore_t completed = dispatch_semaphore_create(0);
        [b addCompletedHandler:^(id<MTLCommandBuffer>) {
            dispatch_semaphore_signal(completed);
        }];
        [b commit];
        require(dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 5LL*NSEC_PER_SEC)) == 0,
                GL_FAILED);
        require(b.status == MTLCommandBufferStatusCompleted, GL_FAILED);
        double start = b.GPUStartTime, end = b.GPUEndTime;
        if (std::isfinite(start) && std::isfinite(end) && start > 0 && end > start && end-start < 60)
            reply->gpu_ns = static_cast<uint64_t>((end-start)*1e9 + 0.5);
    }

    // This single scratch buffer is used only between completed batches.
    // Padded rows keep arbitrary guest widths valid for texture blits.
    uint8_t *scratch(NSUInteger bytes) {
        constexpr NSUInteger max = GLINK_LIMIT + GLINK_FRAMES * GLINK_DIM * 256u;
        require(bytes && bytes <= max, GL_INVALID);
        if (!staging || staging.length < bytes)
            staging = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        require(staging && staging.contents);
        return static_cast<uint8_t *>(staging.contents);
    }

    static void copyRows(uint8_t *dst, NSUInteger dstPitch, const uint8_t *src,
                         NSUInteger srcPitch, NSUInteger widthBytes, NSUInteger rows) {
        if (dstPitch == widthBytes && srcPitch == widthBytes) {
            std::memcpy(dst, src, widthBytes*rows);
            return;
        }
        for (NSUInteger y = 0; y < rows; ++y)
            std::memcpy(dst + y*dstPitch, src + y*srcPitch, widthBytes);
    }

    void upload(id<MTLTexture> t, const uint8_t *data, unsigned count, GLReply *reply) {
        require(t && count && count <= GLINK_FRAMES, GL_INVALID);
        NSUInteger row = t.width*4, pitch = (row + 255) & ~NSUInteger(255);
        NSUInteger size = pitch*t.height;
        auto bytes = scratch(size*count);
        copyRows(bytes, pitch, data, row, row, t.height*count);
        auto b = begin();
        auto e = [b blitCommandEncoder];
        require(e != nil, GL_FAILED);
        for (unsigned i = 0; i < count; ++i)
            [e copyFromBuffer:staging sourceOffset:size*i sourceBytesPerRow:pitch sourceBytesPerImage:size
                   sourceSize:MTLSizeMake(t.width, t.height, 1) toTexture:t destinationSlice:0
             destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e endEncoding];
        finish(b, reply);
    }

    void readTexture(id<MTLTexture> t, GLReply *reply, uint8_t *out) {
        require(t && out, GL_INVALID);
        NSUInteger row = t.width*4, pitch = (row + 255) & ~NSUInteger(255);
        require(row*t.height <= GLINK_LIMIT, GL_INVALID);
        auto bytes = scratch(pitch*t.height);
        auto b = begin();
        auto e = [b blitCommandEncoder];
        require(e != nil, GL_FAILED);
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(t.width, t.height, 1) toBuffer:staging destinationOffset:0
       destinationBytesPerRow:pitch destinationBytesPerImage:pitch*t.height];
        [e endEncoding];
        finish(b, reply);
        copyRows(out, row, bytes, pitch, row, t.height);
        reply->bytes = static_cast<uint32_t>(row*t.height);
    }

    void render(const GLRequest& req, const uint8_t *data, GLReply *reply) {
        auto b = begin();
        bool show = (req.flags & GL_SHOW) != 0;
        id<MTLTexture> target = color;
        for (unsigned i = 0; i < req.count; ++i) {
            GLPass p = take<GLPass>(data);
            bool is3D = p.mode == GL_WORLD;
            // A previously published frame may still be sampled by another
            // queue. Never render into it again, even after the UI is hidden.
            if (i == 0 && (show || published || !target || target.width != p.width || target.height != p.height))
                target = texture(p.width, p.height, MTLPixelFormatBGRA8Unorm);
            auto desc = [MTLRenderPassDescriptor renderPassDescriptor];
            auto c = desc.colorAttachments[0];
            c.texture = target;
            c.loadAction = MTLLoadActionClear;
            c.storeAction = MTLStoreActionStore;
            c.clearColor = MTLClearColorMake(p.clear[0],p.clear[1],p.clear[2],p.clear[3]);
            if (is3D) {
                if (!z || z.width != p.width || z.height != p.height)
                    z = texture(p.width, p.height, MTLPixelFormatDepth32Float);
                desc.depthAttachment.texture = z;
                desc.depthAttachment.clearDepth = 1;
                desc.depthAttachment.loadAction = MTLLoadActionClear;
                desc.depthAttachment.storeAction = MTLStoreActionDontCare;
            }
            auto e = [b renderCommandEncoderWithDescriptor:desc];
            require(e != nil, GL_FAILED);
            [e setRenderPipelineState:(is3D ? world : flat)];
            if (is3D) [e setDepthStencilState:depth];
            [e setVertexBuffer:slots[p.vertex].input offset:0 atIndex:0];
            [e setVertexBytes:p.params length:sizeof p.params atIndex:1];
            [e setFragmentTexture:slots[p.texture].image atIndex:0];
            for (unsigned k = 0; k < p.ranges; ++k) {
                GLRange r = take<GLRange>(data);
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:r.first vertexCount:r.count];
            }
            [e endEncoding];
        }
        finish(b, reply);
        color = target;
        published = show;
        if (show) {
            glink_publish(target, req.sequence);
            if (glink_preview_enabled()) reply->flags |= GL_SHOW;
        }
    }

    void dispatch(const Slot& s, unsigned count, GLReply *reply) {
        require(s.input && s.output && s.count && s.count % 64 == 0, GL_INVALID);
        auto b = begin();
        for (unsigned i = 0; i < count; ++i) {
            auto e = [b computeCommandEncoder];
            require(e != nil, GL_FAILED);
            [e setComputePipelineState:kernel];
            [e setBuffer:s.input offset:0 atIndex:0];
            [e setBuffer:s.output offset:0 atIndex:1];
            [e dispatchThreadgroups:MTLSizeMake(s.count/64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [e endEncoding];
        }
        finish(b, reply);
    }

public:
    GLRenderer() {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        if (!device || !queue) throw std::runtime_error("Metal unavailable");
        NSError *error = nil;
        NSURL *path = [NSBundle.mainBundle URLForResource:@"graphics.metal" withExtension:@"txt"];
#ifdef GLINK_TEST_SHADER_PATH
        if (!path) path = [NSURL fileURLWithPath:[NSString stringWithUTF8String:GLINK_TEST_SHADER_PATH]];
#endif
        if (!path) throw std::runtime_error("Missing bundled graphics library");
        NSString *program = [NSString stringWithContentsOfURL:path encoding:NSUTF8StringEncoding error:&error];
        if (!program) throw std::runtime_error("Unable to read bundled graphics library");
        auto library = [device newLibraryWithSource:program options:nil error:&error];
        auto vs = [library newFunctionWithName:@"vs"];
        auto ps = [library newFunctionWithName:@"ps"];
        auto sim = [library newFunctionWithName:@"simulate"];
        if (!vs || !ps || !sim) throw std::runtime_error("Invalid Metal library");
        kernel = [device newComputePipelineStateWithFunction:sim error:&error];
        if (!kernel || kernel.maxTotalThreadsPerThreadgroup < 64) throw std::runtime_error("No compute pipeline");
        auto d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = MTLCompareFunctionLess;
        d.depthWriteEnabled = YES;
        depth = [device newDepthStencilStateWithDescriptor:d];
        auto p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = vs;
        p.fragmentFunction = ps;
        auto c = p.colorAttachments[0];
        c.pixelFormat = MTLPixelFormatBGRA8Unorm;
        p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        world = [device newRenderPipelineStateWithDescriptor:p error:&error];
        p.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
        c.blendingEnabled = YES;
        c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        c.sourceAlphaBlendFactor = MTLBlendFactorOne;
        c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        flat = [device newRenderPipelineStateWithDescriptor:p error:&error];
        if (!depth || !world || !flat) throw std::runtime_error("Missing Metal graphics pipeline");
    }

    GLRenderer(const GLRenderer&) = delete;
    GLRenderer& operator=(const GLRenderer&) = delete;

    // Caller has already passed glink_validate for this connection. Report
    // completion only after the GPU fence (or a synchronous host-side copy).
    uint32_t execute(const GLRequest *req, const uint8_t *in, GLReply *reply, uint8_t *out) {
        @autoreleasepool {
            try {
                require(req && reply && req->slot < GLINK_SLOTS && (!req->bytes || in), GL_INVALID);
                auto& slot = slots[req->slot];
                reply->gpu_ns = reply->completed = reply->bytes = 0;
                uint32_t completed = 1;
                switch (req->op) {
                    case GL_VERTEX:
                    case GL_STATES: {
                        Slot tmp;
                        tmp.count = req->count;
                        tmp.input = [device newBufferWithBytes:in length:req->bytes options:MTLResourceStorageModeShared];
                        require(tmp.input != nil);
                        if (req->op == GL_STATES) {
                            tmp.output = [device newBufferWithLength:req->bytes options:MTLResourceStorageModeShared];
                            require(tmp.output != nil);
                        }
                        slot = tmp;
                        break;
                    }
                    case GL_TEXTURE: {
                        GLImage image = take<GLImage>(in);
                        Slot tmp;
                        tmp.image = texture(image.width,image.height,MTLPixelFormatRGBA8Unorm);
                        upload(tmp.image, in, 1, reply);
                        slot = tmp;
                        break;
                    }
                    case GL_DRAW: render(*req, in, reply); completed = req->count; break;
                    case GL_DISPATCH: dispatch(slot, req->count, reply); completed = req->count; break;
                    case GL_UPLOAD: upload(slot.image, in, req->count, reply); completed = req->count; break;
                    case GL_READ_COLOR: readTexture(color, reply, out); break;
                    case GL_READ_TEXTURE: readTexture(slot.image, reply, out); break;
                    case GL_READ_STATES: {
                        require(out && slot.output && slot.output.contents && slot.output.length <= GLINK_LIMIT, GL_INVALID);
                        std::memcpy(out, slot.output.contents, slot.output.length);
                        reply->bytes = static_cast<uint32_t>(slot.output.length);
                        break;
                    }
                    case GL_RELEASE: slot = Slot{}; break;
                    case GL_HIDE: glink_clear_preview(); break;
                    default: return GL_UNSUPPORTED;
                }
                reply->completed = completed;
                return GL_OK;
            } catch (const Failure& f) {
                return f.status;
            }
        }
    }
};
