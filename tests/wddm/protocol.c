// SPDX-License-Identifier: GPL-2.0-or-later
// Drive actual split virtqueues, capability enumeration and context commands.
// Only renderer entry points, RAM storage and unrelated handlers are doubles.
#include "gpu3d.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, packets;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr,"GPU protocol check %d, packet %u: %s\n",__LINE__,packets,#x); exit(1); \
} } while (0)

enum { DESC=32, AVAIL=256, USED=384, CMD=513, TAIL=800, RESP=4097, REST=4201,
       QSIZE=8, CONTEXT=35, RESOURCE=17, FENCE=1, RING=2 };
static Hv3 gpu;
static HvVirtio virt;
static _Alignas(16) uint8_t ram[8192], request[2048], response[2048];
static int bound, fail_bind, fail_create, fail_submit, defer_mode;
static unsigned attached, detached, canceled, destroyed, submits, fences;
static uint32_t disabled, missing, bad_version;
static const uint32_t ids[]={1,2,4,7}, versions[]={1,2,0,0}, sizes[]={308,1408,160,60}, wire[]={1,2,1,2};
static Hv3Header pending;

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t n) {
    (void)m;
    return pa < sizeof ram && n <= sizeof ram-pa ? ram+pa : NULL;
}
int hv3_egl_bind(Hv3 *g) {
    CHECK(g==&gpu && !bound);
    if (fail_bind) return -1;
    bound=1;
    return 0;
}
void hv3_egl_unbind(Hv3 *g) { CHECK(g==&gpu && bound); bound=0; }
void hv3_cancel_context(Hv3 *g,uint32_t id) {
    CHECK(bound && hv3_context(g,id)); canceled++;
}
int hv3_defer(Hv3 *g,const HvVirtqElem *e,const Hv3Header *reply) {
    CHECK(bound && g==&gpu && virt.q[0].out[e->head]);
    CHECK(reply->op==H3_OK && (reply->flags&FENCE));
    pending=*reply;
    fences++;
    return defer_mode;
}
Hv3Resource *hv3_resource(Hv3 *g,uint32_t id) {
    return id==RESOURCE ? &g->resources[0] : NULL;
}
static uint32_t routed;
static uint32_t unexpected(Hv3 *g,const uint8_t *cmd,uint32_t size,uint8_t *out,
                           uint32_t *len,uint32_t route) {
    CHECK(bound && g==&gpu && cmd && size>=24 && out && len);
    routed=route;
    *len=0;
    return H3_RES;
}
#define ROUTE(name,id) H3_CMD(name) { return unexpected(g,cmd,size,out,len,id); }
ROUTE(hv3_blob_cmd,1)
ROUTE(hv3_resource_cmd,2)
ROUTE(hv3_display_cmd,3)
ROUTE(hv3_transfer_cmd,4)

static unsigned cap_index(uint32_t id) {
    for (unsigned i=0;i<4;++i) if (ids[i]==id) return i;
    CHECK(0); return 0;
}
static void cap_size(uint32_t id,uint32_t *version,uint32_t *bytes) {
    unsigned i=cap_index(id);
    *version=versions[i]; *bytes=(disabled&(1u<<id)) ? 0 : sizes[i];
}
static void fill(uint32_t id,uint32_t version,void *out) {
    unsigned i=cap_index(id);
    CHECK(version<=versions[i]);
    if (id==missing) return;
    uint32_t *p=out;
    p[0]=wire[i]+(id==bad_version);
    p[sizes[i]/4-1]=id;
}
static int create(uint32_t id,uint32_t cap,uint32_t size,const char *label) {
    if (cap==4 && id!=CONTEXT) return fail_create;
    CHECK(bound && id==CONTEXT && cap==7 && size==64 && label[64]==0);
    for (unsigned i=0;i<size;i++) CHECK(label[i]=='x');
    return fail_create;
}
static void destroy(uint32_t id) {
    if (id==CONTEXT) {
        CHECK(bound && canceled==destroyed+1);
        destroyed++;
    }
}
static void attach(int id,int res) { CHECK(bound && id==CONTEXT && res==RESOURCE); attached++; }
static void detach(int id,int res) { CHECK(bound && id==CONTEXT && res==RESOURCE); detached++; }
static int submit(void *p,int id,int words) {
    CHECK(bound && id==CONTEXT && words>0 && !((uintptr_t)p&3));
    /* Changing the original guest sequence after submission must have no
       effect on the immutable command seen by the renderer. */
    memset(ram+TAIL,0,2048);
    CHECK(!memcmp(p,request+32,(size_t)words*4));
    ++submits;
    return fail_submit;
}

static void set32(unsigned offset,uint32_t value) { memcpy(request+offset,&value,4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v,p,4); return v; }
static void prepare(uint32_t op,uint32_t ctx,uint32_t flags,uint32_t ring) {
    memset(request,0,sizeof request);
    Hv3Header h={op,flags,0x1234567800000000ull+packets,ctx,ring};
    memcpy(request,&h,sizeof h);
}
static void desc(unsigned i,uint64_t address,uint32_t n,uint16_t flags) {
    uint8_t *d=ram+DESC+i*16; uint16_t next=(uint16_t)i+1;
    memcpy(d,&address,8); memcpy(d+8,&n,4);
    memcpy(d+12,&flags,2); memcpy(d+14,&next,2);
}
static void send_cmd(unsigned size,unsigned capacity,uint32_t status,unsigned expected) {
    ++packets;
    CHECK(size<=sizeof request && capacity<=sizeof response);
    Hv3Header sent;
    memcpy(&sent,request,sizeof sent);
    /* Split both headers and bodies, including through individual fields. */
    unsigned cut=size>32 ? 32 : 13, split=capacity>12 ? 12 : 1;
    memcpy(ram+CMD,request,cut); memcpy(ram+TAIL,request+cut,size-cut);
    memset(ram+RESP,0xa5,13); memset(ram+REST,0xa5,sizeof response+1);
    desc(0,CMD,cut,1); desc(1,TAIL,size-cut,1);
    desc(2,RESP,split,3); desc(3,REST,capacity-split,2);
    HvVirtq *q=&virt.q[0];
    uint16_t slot=q->last_avail%QSIZE, seq=q->last_avail+1;
    memset(ram+AVAIL+4+slot*2,0,2); memcpy(ram+AVAIL+2,&seq,2);
    HvVirtqElem elem;
    CHECK(hv_virtq_pop(&virt,0,&elem)==1 && elem.nseg==4);
    uint64_t prev=gpu.errors;
    int written=hv3_control(&gpu,&elem);
    CHECK(!bound && gpu.commands==packets);
    CHECK(gpu.errors-prev==(status>=H3_ERR));
    if (defer_mode==1 && status==H3_OK) {
        CHECK(written==-1 && q->out[0] && ram[RESP]==0xa5 && ram[REST]==0xa5);
        CHECK(pending.ctx==sent.ctx && pending.fence==sent.fence &&
              pending.flags==sent.flags && pending.ring==(sent.flags&RING ? sent.ring&255 : 0));
        written=hv_virtq_write(&virt,&elem,0,&pending,sizeof pending);
    }
    CHECK(written==(int)expected);
    CHECK(ram[RESP+split]==0xa5 && ram[REST+(expected ? expected-split : 0)]==0xa5);
    if (expected) {
        CHECK(expected>=sizeof sent && expected<=capacity);
        memcpy(response,ram+RESP,split); memcpy(response+split,ram+REST,expected-split);
        Hv3Header h; memcpy(&h,response,sizeof h);
        CHECK(h.op==status && h.ctx==sent.ctx);
        CHECK(h.flags==(sent.flags&3) && h.fence==((sent.flags&FENCE) ? sent.fence : 0));
        CHECK(h.ring==((sent.flags&RING) ? sent.ring&255 : 0));
    }
    hv_virtq_push(&virt,0,&elem,(uint32_t)written);
    uint16_t idx; memcpy(&idx,ram+USED+2,2);
    CHECK(!q->out[0] && idx==seq && get32(ram+USED+8+slot*8)==expected);
}
static void caps(void) {
    disabled=1u<<7; CHECK(hv3_discover(&gpu)!=0 && !gpu.ncaps);
    disabled=(1u<<1)|(1u<<2); CHECK(hv3_discover(&gpu)!=0 && !gpu.ncaps);
    disabled=0; missing=7; CHECK(hv3_discover(&gpu)!=0 && !gpu.ncaps);
    missing=0; bad_version=7; CHECK(hv3_discover(&gpu)!=0 && !gpu.ncaps);
    bad_version=0; fail_create=EINVAL; CHECK(!hv3_discover(&gpu) && gpu.ncaps==3);
    fail_create=0; CHECK(!hv3_discover(&gpu) && gpu.ncaps==4);
    for (unsigned i=0;i<4;i++) {
        prepare(0x108,0,0,0); set32(24,i);
        send_cmd(32,39,H3_PARAM,24); send_cmd(32,40,H3_INFO,40);
        CHECK(get32(response+24)==ids[i] && get32(response+28)==versions[i] &&
              get32(response+32)==sizes[i] && !get32(response+36));
        prepare(0x109,0,0,0); set32(24,ids[i]); set32(28,versions[i]);
        send_cmd(32,sizes[i]+23,H3_PARAM,24); send_cmd(32,sizes[i]+24,H3_CAP,sizes[i]+24);
        CHECK(get32(response+24)==wire[i] && get32(response+20+sizes[i])==ids[i]);
        set32(28,versions[i]+1); send_cmd(32,2048,H3_PARAM,24);
    }
    prepare(0x108,0,0,0); set32(24,4); send_cmd(32,40,H3_INFO,40);
    for(unsigned i=24;i<40;i++) CHECK(response[i]==0);
    prepare(0x109,0,0,0); set32(24,3); send_cmd(32,1024,H3_PARAM,24);
    set32(24,7); missing=7; send_cmd(32,84,H3_ERR,24); missing=0;
}

int main(void) {
    virt.q[0]=(HvVirtq){.size=QSIZE,.desc=DESC,.avail=AVAIL,.used=USED};
    gpu.v=&virt;
    gpu.api=(Hv3API){.get_cap_set=cap_size,.fill_caps=fill,.context_create_with_flags=create,
        .context_destroy=destroy,.ctx_attach_resource=attach,.ctx_detach_resource=detach,.submit_cmd=submit};
    caps();
    prepare(0x200,CONTEXT,0,0); set32(24,64); set32(28,7); memset(request+32,'x',64);
    for (unsigned n=24;n<96;n++) send_cmd(n,24,H3_PARAM,24);
    fail_create=ENOMEM; send_cmd(96,24,H3_NOMEM,24); CHECK(!hv3_context(&gpu,CONTEXT));
    fail_create=0; send_cmd(96,24,H3_OK,24); CHECK(hv3_context(&gpu,CONTEXT)->cap==7);
    send_cmd(96,24,H3_CTX,24);
    for (unsigned op=0x202;op<=0x203;op++) {
        prepare(op,CONTEXT,FENCE,0); set32(24,RESOURCE+1); send_cmd(32,24,H3_RES,24);
        set32(24,RESOURCE); send_cmd(32,24,H3_OK,24);
    }
    CHECK(attached==1 && detached==1);
    defer_mode=1;
    for (unsigned ring=0;ring<64;ring++) {
        prepare(0x207,CONTEXT,FENCE|RING,ring);
        unsigned bytes=ring*20;
        set32(24,bytes);
        for (unsigned i=0;i<bytes;i++) request[32+i]=(uint8_t)(ring+i*3);
        send_cmd(32+bytes,24,H3_OK,24);
    }
    CHECK(submits==63 && gpu.submits==64 && fences==66);
    prepare(0x207,CONTEXT,FENCE|RING,64); send_cmd(32,24,H3_PARAM,24);
    prepare(0x207,CONTEXT,RING,0); send_cmd(32,24,H3_PARAM,24);
    prepare(0x207,CONTEXT,0,0); set32(24,3); send_cmd(35,24,H3_PARAM,24);
    set32(24,4); send_cmd(35,24,H3_PARAM,24);
    fail_submit=EINVAL; send_cmd(36,24,H3_ERR,24); fail_submit=0;
    CHECK(gpu.submits==64 && submits==64);
    prepare(0x201,CONTEXT,FENCE,0); send_cmd(24,24,H3_OK,24);
    CHECK(!hv3_context(&gpu,CONTEXT) && canceled==1 && destroyed==1);
    send_cmd(24,24,H3_CTX,24); defer_mode=0;
    prepare(0x108,0,0,0); send_cmd(23,40,H3_PARAM,0); send_cmd(32,23,H3_PARAM,0);
    fail_bind=1; send_cmd(32,40,H3_ERR,24); fail_bind=0;
    prepare(0x20a,0,0,0); send_cmd(32,24,H3_ERR,24);
    static const unsigned routes[][2]={{0x10c,1},{0x208,1},{0x209,1},{0x101,2},{0x102,2},
        {0x106,2},{0x107,2},{0x204,2},{0x103,3},{0x104,3},{0x10d,3},{0x105,4},{0x205,4},{0x206,4}};
    for(unsigned i=0;i<sizeof routes/sizeof routes[0];i++){
        routed=0; prepare(routes[i][0],0,0,0); send_cmd(96,32,H3_RES,24);
        CHECK(routed==routes[i][1]);
    }
    CHECK(hv_virtq_pop(&virt,0,&(HvVirtqElem){0})==0);
    printf("WDDM protocol: %u split packets, %u checks, %u fence handoffs (mock renderer)\n",
           packets,checks,fences);
    return 0;
}
