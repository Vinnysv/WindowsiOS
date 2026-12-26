// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "scene.hpp"

namespace gfx {
inline void require(bool b,const char *s){ if(!b)throw std::runtime_error(s); }
struct Apple {
    Data data;
    id<MTLDevice> dev=MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline[2];
    id<MTLComputePipelineState> cs;
    id<MTLDepthStencilState> depth;
    id<MTLTexture> tex,color[2],z[2],dest;
    id<MTLBuffer> vertices[3],input,output,src,check;
    Apple() {
        require(dev!=nil,"No Metal device");
        queue=[dev newCommandQueue];
        NSError *err=nil;
        NSURL *path=[NSBundle.mainBundle URLForResource:@"graphics" withExtension:@"metal"];
        NSString *program=[NSString stringWithContentsOfURL:path encoding:NSUTF8StringEncoding error:&err];
        require(program!=nil,"Missing Metal shader source");
        auto library=[dev newLibraryWithSource:program options:nil error:&err];
        require(library!=nil,"Metal shader compilation failed");
        cs=[dev newComputePipelineStateWithFunction:[library newFunctionWithName:@"simulate"] error:&err];
        for(int i=0;i<2;++i){
            auto p=[MTLRenderPipelineDescriptor new];
            p.vertexFunction=[library newFunctionWithName:@"vs"];
            p.fragmentFunction=[library newFunctionWithName:@"ps"];
            auto c=p.colorAttachments[0];
            c.pixelFormat=MTLPixelFormatBGRA8Unorm;
            if(i) p.depthAttachmentPixelFormat=MTLPixelFormatDepth32Float;
            else {
                c.blendingEnabled=YES;
                c.sourceRGBBlendFactor=MTLBlendFactorSourceAlpha;
                c.destinationRGBBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
                c.sourceAlphaBlendFactor=MTLBlendFactorOne;
                c.destinationAlphaBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
            }
            pipeline[i]=[dev newRenderPipelineStateWithDescriptor:p error:&err];
            color[i]=texture(640u<<i,360u<<i,MTLPixelFormatBGRA8Unorm,MTLStorageModePrivate);
            z[i]=texture(640u<<i,360u<<i,MTLPixelFormatDepth32Float,MTLStorageModePrivate);
        }
        auto d=[MTLDepthStencilDescriptor new];d.depthCompareFunction=MTLCompareFunctionLess;
        d.depthWriteEnabled=YES; depth=[dev newDepthStencilStateWithDescriptor:d];
        auto buffer=[&](const auto& v) {
            return [dev newBufferWithBytes:v.data() length:v.size()*sizeof(v[0]) options:MTLResourceStorageModeShared];
        };
        vertices[0]=buffer(data.scroll);vertices[1]=buffer(data.city);vertices[2]=buffer(data.fill);
        input=buffer(data.states);output=buffer(data.states);
        src=buffer(data.pixels);
        check=[dev newBufferWithLength:1280*720*4 options:MTLResourceStorageModeShared];
        tex=texture(side,side,MTLPixelFormatRGBA8Unorm,MTLStorageModeShared);
        dest=texture(side,side,MTLPixelFormatRGBA8Unorm,MTLStorageModePrivate);
        [tex replaceRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0 withBytes:data.pixels.data() bytesPerRow:4*side];
        require(queue&&cs&&pipeline[0]&&pipeline[1]&&depth&&vertices[0]&&vertices[1]&&vertices[2]&&
                input&&output&&src&&check,"Metal resource allocation failed");
    }
    id<MTLTexture> texture(unsigned w,unsigned h,MTLPixelFormat format,MTLStorageMode mode){
        auto p=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
        p.storageMode=mode;p.usage=format==MTLPixelFormatRGBA8Unorm?MTLTextureUsageShaderRead:MTLTextureUsageRenderTarget;
        auto result=[dev newTextureWithDescriptor:p];
        require(result!=nil,"Metal texture allocation failed");
        return result;
    }
    void encode(id<MTLCommandBuffer> b,Job j,unsigned frame,id<MTLTexture> target){
        if(j==Upload){
            auto bl=[b blitCommandEncoder];
            [bl copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:side*4 sourceBytesPerImage:side*side*4
                sourceSize:MTLSizeMake(side,side,1) toTexture:dest destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0,0,0)];
            [bl endEncoding];return;
        }
        if(j==Compute){
            auto e=[b computeCommandEncoder];
            [e setComputePipelineState:cs];[e setBuffer:input offset:0 atIndex:0];[e setBuffer:output offset:0 atIndex:1];
            [e dispatchThreadgroups:MTLSizeMake(cells/64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [e endEncoding];return;
        }
        int hd=j==HD||j==Fill,world=j==City||j==HD||j==Calls;
        auto p=[MTLRenderPassDescriptor renderPassDescriptor];
        auto c=p.colorAttachments[0];
        c.texture=target?target:color[hd];c.loadAction=MTLLoadActionClear;c.storeAction=MTLStoreActionStore;
        c.clearColor=MTLClearColorMake(.035,.064,.115,1.);
        if(world){
            p.depthAttachment.texture=z[hd];p.depthAttachment.clearDepth=1;
            p.depthAttachment.loadAction=MTLLoadActionClear;p.depthAttachment.storeAction=MTLStoreActionDontCare;
        }
        auto e=[b renderCommandEncoderWithDescriptor:p];
        [e setRenderPipelineState:pipeline[world]];
        if(world)[e setDepthStencilState:depth];
        [e setVertexBuffer:vertices[world?1:j==Scroll?0:2] offset:0 atIndex:0];
        V4 t=params(j,frame); [e setVertexBytes:&t length:sizeof(t) atIndex:1];
        [e setFragmentTexture:tex atIndex:0];
        unsigned step=j==Calls?36u:(world?data.city.size():j==Scroll?data.scroll.size():data.fill.size());
        unsigned count=j==Calls?towers:1;
        for(unsigned k=0;k<count;k++)
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:k*step vertexCount:step];
        [e endEncoding];
    }
    void finish(id<MTLCommandBuffer> b){
        [b commit];[b waitUntilCompleted];
        require(b.status==MTLCommandBufferStatusCompleted,"Metal command failed");
    }
    void validate(Job j){
        @autoreleasepool {
            auto b=[queue commandBuffer]; encode(b,j,0,nil);
            if(j!=Compute) {
                auto image=j==Upload?dest:color[j==HD||j==Fill];
                auto bl=[b blitCommandEncoder];
                [bl copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                    sourceSize:MTLSizeMake(image.width,image.height,1) toBuffer:check destinationOffset:0
                    destinationBytesPerRow:image.width*4 destinationBytesPerImage:image.width*image.height*4];
                [bl endEncoding];
            }
            finish(b);
            if(j==Compute){
                auto out=(V4*)output.contents;
                for(unsigned k=0;k<cells;k+=181) {
                    auto v=iterate(data.states[k]); auto u=out[k];
                    require(fabs(v.x-u.x)+fabs(v.y-u.y)+fabs(v.z-u.z)+fabs(v.w-u.w)<.001,"Compute result mismatch");
                }
            }else if(j==Upload){
                require(!memcmp(check.contents,data.pixels.data(),data.pixels.size()*4),"Upload mismatch");
            }else{
                auto data32=(unsigned*)check.contents;
                unsigned changes=0;
                for(unsigned i=1;i<scenes[j].width*scenes[j].height;i+=43) changes+=data32[i]!=data32[0];
                require(changes>8,"Blank Metal frame");
            }
        }
    }
    void visible(Report& r,CAMetalLayer *layer,Job j){
        auto stamps=[NSMutableArray<NSNumber*> array];
        auto pending=dispatch_group_create();
        double begin=now();
        unsigned n=0;
        while(now()-begin<1.35 && n<320) {
            @autoreleasepool {
                auto drawable=[layer nextDrawable];
                require(drawable!=nil,"Display unavailable. Keep the app open.");
                auto b=[queue commandBuffer];
                encode(b,j,n++,drawable.texture);
                dispatch_group_enter(pending);
                [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                    @synchronized(stamps){ if(shown.presentedTime>0)[stamps addObject:@(shown.presentedTime)]; }
                    dispatch_group_leave(pending);
                }];
                [b presentDrawable:drawable];finish(b);
            }
        }
        long rc=dispatch_group_wait(pending,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC));
        string key=j==City?"display_city":"display_scroll";
        r.num(key+"_submitted",n,"count");
        if(rc||stamps.count<4){r.info(key+"_status","Presentation timestamps unavailable");return;}
        NSArray<NSNumber*> *sorted=[stamps sortedArrayUsingSelector:@selector(compare:)];
        vector<double> delta;
        for(unsigned i=1;i<sorted.count;i++)delta.push_back(1000*(sorted[i].doubleValue-sorted[i-1].doubleValue));
        r.timings(key,delta);
        r.num(key+"_rate",delta.size()/(sorted.lastObject.doubleValue-sorted.firstObject.doubleValue),"frames/s");
    }
};
} // namespace gfx
