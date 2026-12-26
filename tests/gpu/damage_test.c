// SPDX-License-Identifier: GPL-2.0-or-later
/* CPU-side differential checks of framebuffer updates. The timing comparison
   models texture uploads with memory copies. It does not time Metal. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "fb_damage.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct {
    unsigned width, height, stride;
    uint8_t *src, *ref, *dst;
} Frame;

static Frame make_frame(unsigned w, unsigned h, unsigned padding) {
    Frame f = {w,h,4*w+padding,NULL,NULL,NULL};
    f.src = malloc((size_t)(h-1)*f.stride + 4*w); /* no padding past the last row */
    f.ref = malloc((size_t)w*h*4);
    f.dst = malloc((size_t)w*h*4);
    CHECK(f.src && f.ref && f.dst);
    memset(f.src, 0x57, (size_t)(h-1)*f.stride + 4*w);
    memset(f.ref, 0, (size_t)w*h*4);
    memset(f.dst, 0, (size_t)w*h*4);
    return f;
}

static void destroy_frame(Frame *f) {
    free(f->src);
    free(f->ref);
    free(f->dst);
}

static void full_copy(const Frame *f, uint8_t *out) {
    if (f->stride == 4*f->width) memcpy(out, f->src, (size_t)f->stride*f->height);
    else for (unsigned y=0; y<f->height; ++y)
        memcpy(out+(size_t)y*4*f->width, f->src+(size_t)y*f->stride, 4*f->width);
}

/* Same sample positions as the original firmware path. memcpy also works
   for the intentionally unaligned scanlines in this test. */
static uint64_t sparse_hash(const Frame *f) {
    unsigned words=f->width/2, dy=f->height>128?f->height/128:1;
    unsigned dx=words>64?words/64:1;
    uint64_t h=((uint64_t)f->width<<32)^f->height^f->stride;
    for (unsigned y=0; y<f->height; y+=dy) {
        const uint8_t *row=f->src+(size_t)y*f->stride;
        for (unsigned x=0; x<words; x+=dx) {
            uint64_t v;
            memcpy(&v, row+8*x, sizeof v);
            h=(h^v)*UINT64_C(0x9e3779b97f4a7c15);
        }
    }
    return h?h:1;
}

static uint32_t rng=0xc117159u;
static unsigned rand32(void) {
    rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
    return rng;
}

static void text_row(Frame *f, unsigned y0, unsigned shade) {
    /* A single line of small glyph-like strokes with fractional coverage. */
    for (unsigned y=0; y<12 && y+y0<f->height; ++y) {
        uint8_t *p=f->src+(size_t)(y0+y)*f->stride;
        for (unsigned x=0; x<f->width && x<328; ++x) {
            unsigned stroke=x%8;
            if (stroke<3 || (y==6 && stroke<6)) {
                uint8_t a=(uint8_t)(shade+(stroke==1?153:37));
                p[4*x]=a; p[4*x+1]=a/2; p[4*x+2]=a/3;
            }
        }
    }
}

static unsigned scans;
static void exercise(HvFbDamage *d, Frame *f, unsigned n) {
    uint8_t pending[HV_FB_DAMAGE_MAX_BANDS]={0};
    const unsigned row=4*f->width, pitch=row+11;
    const size_t size=(size_t)row*f->height;
    uint8_t *staging=malloc((size_t)pitch*f->height);
    CHECK(staging);
    for (unsigned t=0; t<n; ++t) {
        unsigned y=rand32()%f->height, x=rand32()%f->width;
        int force=t%31==13, invalid=t%29==23;
        if (invalid) hv_fb_damage_invalidate(d);
        if (t%9==2) text_row(f,y,t);
        else if (t%9==6) memset(f->src,t,(size_t)(f->height-1)*f->stride+row);
        else if (t%9==4 && f->stride>row && f->height>1)
            f->src[(size_t)(y%(f->height-1))*f->stride+row]^=1;
        else if (t%9!=0) f->src[(size_t)y*f->stride+4*x+(t%4)]^=1;

        /* Independent row-by-row oracle. Combine dirty rows across any
           skipped frames, but always expect the most recent pixel values. */
        for (unsigned i=0; i<f->height; ++i)
            if (!t || force || invalid || memcmp(f->src+(size_t)i*f->stride,f->ref+(size_t)i*row,row))
                pending[i/HV_FB_DAMAGE_ROWS]=1;
        full_copy(f,f->ref);
        int rc=hv_fb_damage_scan(d,f->src,f->width,f->height,f->stride,force);
        ++scans;
        CHECK(rc>=0 && d->width==f->width && d->height==f->height && d->stride==row);
        CHECK(!memcmp(d->pixels,f->ref,size));
        CHECK(d->count<=HV_FB_DAMAGE_MAX_BANDS);
        unsigned band=0;
        for (unsigned i=0; i<f->height;) {
            if (!pending[i/HV_FB_DAMAGE_ROWS]) { ++i; continue; }
            unsigned start=i;
            while (i<f->height && pending[i/HV_FB_DAMAGE_ROWS]) ++i;
            CHECK(band<d->count && d->bands[band].y==start && d->bands[band].height==i-start);
            ++band;
        }
        CHECK(d->count==band && rc==(band!=0));
        if (t+1<n && t%7<3) continue;  /* no drawable available */
        memset(staging,0xcc,(size_t)f->height*pitch);
        CHECK(hv_fb_damage_copy(d,staging,row-1)==-1);
        CHECK(hv_fb_damage_copy(d,staging,pitch)==0);
        for (unsigned i=0; i<f->height; ++i) {
            uint8_t *line=staging+(size_t)i*pitch;
            int dirty=pending[i/HV_FB_DAMAGE_ROWS];
            if (dirty) memcpy(f->dst+(size_t)i*row,line,row);
            for (unsigned j=dirty?row:0; j<pitch; ++j) CHECK(line[j]==0xcc);
        }
        CHECK(!memcmp(f->ref,f->dst,size));
        hv_fb_damage_commit(d);
        CHECK(hv_fb_damage_scan(d,f->src,f->width,f->height,f->stride,0)==0);
        memset(pending,0,sizeof pending);
    }
    free(staging);
}

static void edges(void) {
    HvFbDamage d={0};
    Frame f=make_frame(800,600,7);
    CHECK(hv_fb_damage_scan(&d,f.src,800,600,f.stride,0)==1);
    hv_fb_damage_commit(&d);
    uint64_t before=sparse_hash(&f);
    f.src[f.stride+11]^=1;
    CHECK(before==sparse_hash(&f)); /* single byte missed by sparse sampling */
    CHECK(hv_fb_damage_scan(&d,f.src,800,600,f.stride,0)==1);
    CHECK(d.count==1 && d.bands[0].y==0 && d.bands[0].height==16);
    /* Abandon this frame, undo it and change only the last pixel. */
    f.src[f.stride+11]^=1;
    f.src[599*f.stride+3199]^=1;
    CHECK(hv_fb_damage_scan(&d,f.src,800,600,f.stride,0)==1);
    CHECK(d.count==2 && d.bands[1].y==592 && d.bands[1].height==8);
    CHECK(hv_fb_damage_scan(&d,f.src,800,600,3199,0)==-1);
    CHECK(hv_fb_damage_scan(&d,NULL,800,600,f.stride,0)==-1);
    CHECK(hv_fb_damage_scan(&d,f.src,0,600,f.stride,0)==-1);
    CHECK(hv_fb_damage_scan(&d,f.src,1,8193,f.stride,0)==-1);
    CHECK(d.count==2 && d.bands[0].y==0 && d.bands[1].y==592);
    full_copy(&f,f.ref);
    f.src[599*f.stride+3199]^=1; /* guest writes after the lock is dropped */
    memset(f.dst,0x57,800*600*4);
    CHECK(!hv_fb_damage_copy(&d,f.dst,3200));
    CHECK(!memcmp(f.dst,f.ref,800*600*4));
    destroy_frame(&f);
    /* Resize while work is pending, then change input pitch only. */
    f=make_frame(17,17,13);
    CHECK(hv_fb_damage_scan(&d,f.src,17,17,f.stride,0)==1);
    CHECK(d.count==1 && d.bands[0].height==17);
    hv_fb_damage_commit(&d);
    CHECK(hv_fb_damage_scan(&d,f.src,17,17,68,0)==0);
    destroy_frame(&f);
    hv_fb_damage_destroy(&d);
}

/* Portable process CPU time, informational only. Each pass sees the same
   moving 12-row text update and emulates the bytes sent to a texture. */
static volatile uint64_t observed;
static void bench(void) {
    const unsigned n=96;
    const char *names[]={"full","sampled","bands"};
    for (int mode=0; mode<3; ++mode) {
        Frame f=make_frame(800,600,0);
        HvFbDamage d={0};
        CHECK(hv_fb_damage_scan(&d,f.src,800,600,f.stride,0)==1);
        hv_fb_damage_commit(&d);
        full_copy(&f,f.dst);
        uint64_t last=sparse_hash(&f);
        size_t bytes=0;
        clock_t begin=clock();
        for (unsigned t=0; t<n; ++t) {
            unsigned y=(53*t)%588;
            text_row(&f,y,t);
            if (mode==2) {
                CHECK(hv_fb_damage_scan(&d,f.src,800,600,f.stride,0)==1);
                CHECK(!hv_fb_damage_copy(&d,f.dst,f.stride));
                for (unsigned i=0; i<d.count; ++i) bytes+=(size_t)d.bands[i].height*f.stride;
                hv_fb_damage_commit(&d);
            } else {
                uint64_t hash=mode?sparse_hash(&f):last;
                if (!mode || hash!=last) {
                    full_copy(&f,f.dst);
                    bytes+=(size_t)f.stride*f.height;
                }
                last=hash;
            }
            observed+=f.dst[y*f.stride];
        }
        double us=1e6*(clock()-begin)/CLOCKS_PER_SEC/n;
        CHECK(!memcmp(f.dst,f.src,(size_t)f.stride*f.height));
        if (mode==2) CHECK(bytes<=(size_t)n*32*f.stride);
        printf("damage %s 800x600 mean %.0f bytes/frame, %.1f us/frame CPU model\n",names[mode],(double)bytes/n,us);
        destroy_frame(&f);
        hv_fb_damage_destroy(&d);
    }
}

int main(void) {
    edges();
    HvFbDamage d={0};
    const unsigned sizes[][4]={{1,1,0,64},{3,15,1,64},{17,16,0,64},{33,17,3,64},
        {129,33,13,64},{259,127,1,64},{800,600,0,96},{801,601,17,64},
        {1280,720,0,24},{2752,2064,0,6},{1,8192,7,32},{8192,1,0,32}};
    for (size_t i=0; i<sizeof sizes/sizeof *sizes; ++i) {
        Frame f=make_frame(sizes[i][0],sizes[i][1],sizes[i][2]);
        exercise(&d,&f,sizes[i][3]);
        destroy_frame(&f);
    }
    hv_fb_damage_destroy(&d);
    CHECK(!d.pixels && !d.width && !d.count);
    bench();
    printf("damage %u differential scans and edge cases passed\n",scans);
    return 0;
}
