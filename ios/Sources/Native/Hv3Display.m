// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include "gpu3d_display.h"
#include "gpu3d.h"
#include "gpu_preview.h"

#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The WDDM driver queues the scanout and flush only after its render fence.
   Each completed flip publishes one texture. No submission from a render
   context alone can replace the currently displayed frame. */
typedef struct {
    uint32_t x, y, w, h;
} Hv3Rect;
typedef struct {
    Hv3Header header;
    Hv3Rect rect;
    uint32_t head, id;
    uint32_t width, height, format, unused, strides[4], offsets[4];
} SetScanout;
_Static_assert(sizeof(SetScanout) == 96, "SET_SCANOUT_BLOB");
_Static_assert(offsetof(SetScanout, width) == 48, "SET_SCANOUT");

@interface Hv3Surface : NSObject {
@public
    SetScanout layout;
    id<MTLTexture> texture;
    void *handle;
    __typeof__(&virgl_renderer_release_handle_for_scanout) releaseHandle;
}
@end

@implementation Hv3Surface
- (void)dealloc {
    /* The pinned renderer owns one retain on the texture. Its texture
       release entry point uses no renderer state and remains loaded after
       cleanup. A linear texture retains its MTLBuffer and shared mapping. */
    if (handle && releaseHandle) releaseHandle(VIRGL_NATIVE_HANDLE_METAL_TEXTURE, handle);
}
@end

/* WindowsiOS runs one local VM. Never call virgl or acquire the framebuffer
   lock while holding this lock. All submissions on the device side are
   serialized by dev_mu. The presentation queue takes immutable snapshots. */
static os_unfair_lock frameLock = OS_UNFAIR_LOCK_INIT;
static Hv3Surface *visible;
static id<MTLTexture> pointer;
static uint32_t ptrX, ptrY, hotX, hotY;
static uint64_t generation;
static uint64_t flip;
static double published;
static _Atomic int forced;
static _Atomic int hasFrame;

void hv3_force_firmware(int enabled) {
    atomic_store(&forced, !!enabled);
    if (enabled) glink_preview_enable(0);
}
int hv3_firmware_forced(void) { return atomic_load_explicit(&forced,memory_order_relaxed); }
int hv3_has_frame(void) { return atomic_load_explicit(&hasFrame,memory_order_acquire); }

int hv3_display_size(uint32_t *w, uint32_t *h) {
    if (!w || !h || hv3_firmware_forced() || !hv3_has_frame()) return 0;
    os_unfair_lock_lock(&frameLock);
    int present = visible != nil;
    if (present) {
        *w = visible->layout.rect.w;
        *h = visible->layout.rect.h;
    }
    os_unfair_lock_unlock(&frameLock);
    return present;
}

id<MTLTexture> hv3_frame(Hv3Frame *frame,id<MTLTexture> __autoreleasing *cursor,
                         id __autoreleasing *owner) {
    if (!hv3_has_frame() || hv3_firmware_forced()) return nil;
    os_unfair_lock_lock(&frameLock);
    Hv3Surface *s = visible;
    id<MTLTexture> image = s ? s->texture : nil;
    if (image) {
        Hv3Rect r = s->layout.rect;
        *frame = (Hv3Frame){generation,r.x,r.y,r.w,r.h,(int64_t)ptrX-hotX,(int64_t)ptrY-hotY,
                            flip,published};
        *cursor = pointer;
        *owner = s;
    }
    os_unfair_lock_unlock(&frameLock);
    return image;
}

static void publish(Hv3Surface *s) {
    __attribute__((objc_precise_lifetime)) Hv3Surface *old;
    os_unfair_lock_lock(&frameLock);
    old = visible;
    visible = s;
    if (s) {
        published = CACurrentMediaTime();
        if (++flip == 0) ++flip;
    }
    if (++generation == 0) ++generation;
    atomic_store_explicit(&hasFrame, s!=nil, memory_order_release);
    os_unfair_lock_unlock(&frameLock);
    (void)old;
}

static void selectSurface(Hv3 *g,Hv3Surface *s) {
    if (g->scanout) CFRelease(g->scanout);
    g->scanout = (__bridge_retained void *)s;
    g->scanout_id = s ? s->layout.id : 0;
}

void hv3_forget_view(Hv3 *g,uint32_t resource) {
    // dev_mu serializes lookup and removal. Already committed Metal work
    // retains its own owner even after Windows releases the resource ID.
    for (size_t i=0;i<sizeof(g->scanout_views)/sizeof(g->scanout_views[0]);i++) {
        if (g->scanout_views[i].view && (!resource || g->scanout_views[i].id==resource)) {
            CFRelease(g->scanout_views[i].view);
            g->scanout_views[i].view=NULL;
            g->scanout_views[i].id=0;
        }
    }
}

void hv3_clear_scanout(Hv3 *g) {
    if (!g) return;
    selectSurface(g,nil);
    hv3_forget_view(g,0);
    publish(nil);
    if (g->display) hv_fb_display_clear_scanout(g->display);
}

void hv3_display_close(Hv3 *g) {
    hv3_clear_scanout(g);
    os_unfair_lock_lock(&frameLock);
    pointer = nil;
    ptrX = ptrY = hotX = hotY = 0;
    os_unfair_lock_unlock(&frameLock);
    hv3_force_firmware(0);
}

static int valid_rect(Hv3Rect r, uint32_t w, uint32_t h) {
    return r.w && r.h && r.x < w && r.y < h && r.w <= w-r.x && r.h <= h-r.y;
}

static int color32(uint32_t format) {
    /* B8G8R8{A,X}8, R10G10B10A2, R8G8B8{A,X}8 */
    return format==1 || format==2 || format==8 || format==67 || format==134;
}

static uint32_t set(Hv3 *g, SetScanout *p, int blob) {
    if (p->head) return H3_HEAD;
    if (!p->id) { hv3_clear_scanout(g); return H3_OK; }
    Hv3Resource *r=hv3_resource(g,p->id);
    if (!r) return H3_RES;
    if (!blob) {
        p->width=r->width;
        p->height=r->height;
        p->format=r->format;
        p->strides[0]=r->width*4u;
    }
    uint32_t pitch=p->strides[0],offset=p->offsets[0];
    if (!valid_rect(p->rect,p->width,p->height) || !color32(p->format) ||
        p->width>8192 || p->height>8192 || pitch<p->width*4u || pitch>65536 || (pitch&3u) ||
        (offset&3u) || (uint64_t)pitch*(p->height-1)+offset+p->width*4u>r->size)
        return H3_PARAM;

    Hv3Surface *previous=(__bridge Hv3Surface *)g->scanout;
    if (previous && !memcmp(&previous->layout.rect, &p->rect, sizeof(*p)-sizeof(p->header)))
        return H3_OK;
    // Each newly imported shmem view maps and wraps an entire backing
    // file. Reuse matching views while the resource lives, including when
    // DWM alternates back buffers. Never reuse content after an ID release.
    const unsigned slots=sizeof(g->scanout_views)/sizeof(g->scanout_views[0]);
    for (unsigned i=0; i<slots; i++) {
        if (g->scanout_views[i].id!=p->id) continue;
        Hv3Surface *cached=(__bridge Hv3Surface *)g->scanout_views[i].view;
        if (cached && !memcmp(&cached->layout.rect,&p->rect,sizeof(*p)-sizeof(p->header))) {
            selectSurface(g,cached);
            return H3_OK;
        }
        hv3_forget_view(g,p->id);
        break;
    }
    Hv3Surface *s=[Hv3Surface new];
    if (!s) return H3_NOMEM;
    s->layout=*p;
    if (g->api.create_handle_for_scanout && g->api.release_handle_for_scanout) {
        void *handle=NULL;
        enum virgl_renderer_native_handle_type type =
            g->api.create_handle_for_scanout(p->id,p->width,p->height,p->format,0,pitch,offset,&handle);
        if (type==VIRGL_NATIVE_HANDLE_METAL_TEXTURE && handle) {
            s->handle=handle;
            s->releaseHandle=g->api.release_handle_for_scanout;
            id<MTLTexture> image=(__bridge id<MTLTexture>)handle;
            if (image.textureType==MTLTextureType2D && image.width>=p->width &&
                image.height>=p->height && (image.usage==MTLTextureUsageUnknown ||
                (image.usage&MTLTextureUsageShaderRead))) s->texture=image;
        } else if (type!=VIRGL_NATIVE_HANDLE_NONE && handle) {
            g->api.release_handle_for_scanout(type,handle);
        }
    }
    if (!s->texture && (p->rect.w>HV_DISPLAY_MAX_WIDTH || p->rect.h>HV_DISPLAY_MAX_HEIGHT))
        return H3_PARAM;
    if (s->texture && r->blob_mem==VIRGL_RENDERER_BLOB_MEM_HOST3D && r->size<=(40ull<<20)) {
        unsigned i=g->next_view++%slots;
        if (g->scanout_views[i].view) CFRelease(g->scanout_views[i].view);
        g->scanout_views[i].id=p->id;
        g->scanout_views[i].view=(__bridge_retained void *)s;
    }
    selectSurface(g,s);
    return H3_OK;
}

/* Read a bounded rectangle from a previously validated guest scatter list. */
static int read_iov(const Hv3Resource *r,const SetScanout *p,uint8_t *dst) {
    uint32_t pitch=p->strides[0], line=p->rect.w*4;
    uint64_t pos=p->offsets[0]+(uint64_t)p->rect.y*pitch+p->rect.x*4;
    uint32_t i=0;
    uint64_t base=0;
    for (unsigned y=0;y<p->rect.h;y++,pos+=pitch) {
        uint64_t addr=pos;
        size_t left=line;
        while (left) {
            while (i<r->niov && addr-base>=r->iov[i].iov_len) base+=r->iov[i++].iov_len;
            if (i==r->niov) return -1;
            size_t off=addr-base, n=r->iov[i].iov_len-off;
            if (n>left) n=left;
            memcpy(dst,(const uint8_t *)r->iov[i].iov_base+off,n);
            left-=n;
            addr+=n;
            dst+=n;
        }
    }
    return 0;
}

static void to_bgra(uint8_t *pixels,size_t count,uint32_t format) {
    if (format==67 || format==134) {
        for (size_t i=0; i<count; ++i, pixels+=4) {
            uint8_t t=pixels[0];pixels[0]=pixels[2];pixels[2]=t;
        }
    } else if (format==8) {
        for (size_t i=0;i<count;++i,pixels+=4) {
            uint32_t c;memcpy(&c,pixels,4);
            pixels[0]=(uint8_t)(c>>22);pixels[1]=(uint8_t)(c>>12);
            pixels[2]=(uint8_t)(c>>2);pixels[3]=255;
        }
    }
}

static uint32_t snapshot(Hv3 *g,Hv3Resource *r,Hv3Surface *s) {
    SetScanout p=s->layout;
    uint32_t stride=p.rect.w*4;
    size_t length=(size_t)stride*p.rect.h;
    // The control-queue lock serializes all scanouts. No other thread
    // can outlive this copy because the display owns its own pixels.
    if (length > g->scanout_capacity) {
        uint8_t *next=realloc(g->scanout_scratch,length);
        if (!next) return H3_NOMEM;
        g->scanout_scratch=next;
        g->scanout_capacity=length;
    }
    uint8_t *data=g->scanout_scratch;
    int rc=-1;
    if (r->blob_mem==VIRGL_RENDERER_BLOB_MEM_GUEST) {
        rc=read_iov(r,&p,data);
    } else if (!r->blob_mem && g->api.transfer_read_iov) {
        memset(data,0,length);
        uint32_t box[6]={p.rect.x,p.rect.y,0,p.rect.w,p.rect.h,1};
        struct iovec v={.iov_base=data,.iov_len=length};
        rc=g->api.transfer_read_iov(r->id,0,0,stride,0,(struct virgl_box *)box,0,&v,1);
    } else if (r->blob_mem && r->mapping) {
        const uint8_t *src=(const uint8_t *)r->mapping+p.offsets[0]+
                           (uint64_t)p.rect.y*p.strides[0]+p.rect.x*4;
        for (unsigned i=0;i<p.rect.h;++i)
            memcpy(data+(size_t)i*stride,src+(size_t)i*p.strides[0],stride);
        rc=0;
    }
    if (!rc) {
        to_bgra(data,length/4,p.format);
        rc=hv_fb_display_set_scanout(g->display,p.rect.w,p.rect.h,data,stride);
    }
    if (rc) return H3_ERR;
    publish(s);
    return H3_OK;
}

H3_CMD(hv3_display_cmd) {
    (void)out;
    if (!g || !g->display || !cmd || !len || size<48) return H3_PARAM;
    *len=0;
    @autoreleasepool {
        SetScanout p={0};
        memcpy(&p,cmd,48);
        if (p.header.op==0x0103 && size==48) return set(g,&p,0);
        if (p.header.op==0x010d && size==sizeof(p)) {
            memcpy(&p,cmd,sizeof(p));
            return set(g,&p,1);
        }
        if (p.header.op!=0x0104 || size!=48) return H3_PARAM;
        /* FLUSH places the resource ID immediately after the rectangle. */
        uint32_t id=p.head;
        if (!id || !hv3_resource(g,id)) return H3_RES;
        if (id!=g->scanout_id || !g->scanout) return H3_OK;
        Hv3Surface *s=(__bridge Hv3Surface *)g->scanout;
        if (!valid_rect(p.rect,s->layout.width,s->layout.height)) return H3_PARAM;
        if (!s->texture) return snapshot(g,hv3_resource(g,id),s);
        publish(s);
        hv_fb_metal_wake(g->display);
        return H3_OK;
    }
}

void hv3_cursor(Hv3 *g,const uint8_t *cmd,uint32_t size) {
    if (!g || !g->display || !cmd || size!=56) return;
    uint32_t words[14];
    memcpy(words,cmd,sizeof words);
    if (words[6]!=0) return;
    uint32_t x=words[7], y=words[8];
    @autoreleasepool {
        if (words[0]==0x0301) {
            hv_fb_display_move_cursor(g->display,x,y);
            os_unfair_lock_lock(&frameLock);
            ptrX=x;ptrY=y;++generation;
            os_unfair_lock_unlock(&frameLock);
            if (hv3_has_frame()) hv_fb_metal_wake(g->display);
            return;
        }
        if (words[0]!=0x0300) return;
        uint32_t cursorId=words[10], hx=words[11], hy=words[12], w=0,h=0;
        id<MTLTexture> cursor=nil;
        uint8_t *pixels=NULL;
        if (cursorId) {
            Hv3Resource *r=hv3_resource(g,cursorId);
            if (!r || !g->api.get_cursor_data || !color32(r->format) ||
                r->width!=64 || r->height!=64 || hx>=64 || hy>=64) return;
            pixels=g->api.get_cursor_data(cursorId,&w,&h);
            if (!pixels || w!=64 || h!=64) {free(pixels);return;}
            to_bgra(pixels,(size_t)w*h,r->format);
            MTLTextureDescriptor *d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:w height:h mipmapped:NO];
            d.storageMode=MTLStorageModeShared; d.usage=MTLTextureUsageShaderRead;
            cursor=[MTLCreateSystemDefaultDevice() newTextureWithDescriptor:d];
            [cursor replaceRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0 withBytes:pixels bytesPerRow:w*4];
        }
        hv_fb_display_set_cursor(g->display,x,y,hx,hy,pixels);
        free(pixels);
        os_unfair_lock_lock(&frameLock);
        pointer=cursor;ptrX=x;ptrY=y;hotX=hx;hotY=hy;++generation;
        os_unfair_lock_unlock(&frameLock);
        if (hv3_has_frame()) hv_fb_metal_wake(g->display);
    }
}
