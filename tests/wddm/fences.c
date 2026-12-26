// SPDX-License-Identifier: GPL-2.0-or-later
/* Real VirtIO queue IO with synthetic RAM and a controllable renderer.
   A callback must never publish a used descriptor from the renderer thread. */
#include "gpu3d.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { N = 64, DESC = 4096, AVAIL = 8192, USED = 12288, DATA = 16384 };
static _Alignas(16) uint8_t ram[DATA + N * 64];
static Hv3 g;
static HvVirtio v;
static pthread_t owner;
static unsigned checks, interrupts, polls;
static unsigned wakeups;
static void notify_ready(HvMachine *m) {
    (void)m;
    __atomic_fetch_add(&wakeups,1,__ATOMIC_RELAXED);
}
static int fail, synchronous, msix;
static uint32_t last_global, poll_token;
static uint64_t last_local;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "fences:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t n) {
    (void)m;
    CHECK(pthread_equal(pthread_self(), owner));
    return pa <= sizeof ram && n <= sizeof ram - pa ? ram + pa : NULL;
}
int hv_pci_msix_enabled(const HvPciDev *p) { CHECK(p == &v.pci); return msix; }
uint64_t hv_pci_bar_addr(HvPciDev *d, int i) { (void)d; (void)i; abort(); }
int hv_pci_mem_enabled(const HvPciDev *d) { (void)d; abort(); }
void hv_gpu_bar_update(HvMachine *m,uint64_t address,int active) {
    (void)m; (void)address; (void)active; abort();
}
void hv_pci_msix_notify(HvPciDev *p, uint16_t vec) {
    CHECK(p == &v.pci && vec == 9 && msix && pthread_equal(pthread_self(), owner));
    ++interrupts;
}
void hv_pci_set_intx(HvPciDev *p, int level) {
    CHECK(p == &v.pci && level == 1 && !msix && pthread_equal(pthread_self(), owner));
    ++interrupts;
}
Hv3Context *hv3_context(Hv3 *s, uint32_t ctx) {
    return ctx == 7 || ctx == 8 ? &s->contexts[ctx] : NULL;
}
static void mock_poll(void) {
    ++polls;
    if (poll_token) {
        hv3_fence(&g, poll_token);
        poll_token = 0;
    }
}
static int global_request(int token, uint32_t ctx) {
    CHECK(ctx == 0 && token != 0);
    last_global = (uint32_t)token;
    if (synchronous) hv3_fence(&g, last_global);
    return fail ? -1 : 0;
}
static int local_request(uint32_t ctx, uint32_t flags, uint32_t ring, uint64_t token) {
    CHECK(hv3_context(&g,ctx) != NULL && !flags && ring < 64 && token);
    last_local = token;
    if (synchronous) hv3_context_fence(&g, ctx, ring, token);
    return fail ? -1 : 0;
}
static uint16_t index_of(unsigned base) {
    uint16_t n;
    memcpy(&n, ram + base + 2, sizeof n);
    return n;
}
static void reset(void) {
    hv3_fences_reset(&g);
    CHECK(!hv3_fences_pending(&g));
    v.q[0]=(HvVirtq){.size=N,.enabled=1,.desc=DESC,.avail=AVAIL,.used=USED,.msix_vector=9};
    memset(ram,0,sizeof ram);
    memset(ram+DATA,0xa5,N*64);
    v.isr=0;
    interrupts=polls=0;
}
static void descriptor(uint16_t id, uint64_t addr, uint32_t len, uint16_t flags) {
    struct {uint64_t addr; uint32_t len; uint16_t flags, next;} desc={addr,len,flags,id+1};
    memcpy(ram+DESC+id*16,&desc,sizeof desc);
}
static HvVirtqElem take(uint16_t id, int split) {
    uint16_t tail=index_of(AVAIL);
    memcpy(ram+AVAIL+4+2*(tail%N),&id,2);
    tail++;
    memcpy(ram+AVAIL+2,&tail,2);
    uint64_t data=DATA+64*id;
    if (split) {
        descriptor(id,0,8,1); /* reader segment */
        descriptor(id+1,data,0,3);
        for (unsigned k=0;k<24;k++) descriptor(id+2+k,data+2*k,1,k<23?3:2);
    } else descriptor(id,data,48,2);
    HvVirtqElem elem={0};
    CHECK(hv_virtq_pop(&v,0,&elem)==1 && elem.head==id && v.q[0].out[id]);
    return elem;
}
static void submit(uint16_t id, Hv3Header h, int split) {
    HvVirtqElem elem=take(id,split);
    CHECK(hv3_defer(&g,&elem,&h)==1);
    CHECK(hv3_defer(&g,&elem,&h)<0); /* no duplicate ownership */
    memset(&elem,0,sizeof elem);
    memset(ram+DESC+16*id,0,16);
    CHECK(hv3_fences_pending(&g));
}
static void expect(uint16_t slot, uint16_t id, Hv3Header h, int split) {
    uint32_t entry[2];
    memcpy(entry,ram+USED+4+8*(slot%N),sizeof entry);
    CHECK(entry[0]==id && entry[1]==sizeof h && !v.q[0].out[id]);
    uint8_t image[64];
    memset(image,0xa5,sizeof image);
    for (unsigned i=0;i<sizeof h;i++) image[i*(split?2:1)] = ((const uint8_t*)&h)[i];
    CHECK(!memcmp(image,ram+DATA+64*id,sizeof image));
}
static void *signal_thread(void *tokens) {
    uint64_t *t=tokens;
    for (int k=N-1;k>=0;k--) {
        hv3_context_fence(&g,7,k,t[k]);
        hv3_context_fence(&g,7,k,t[k]);
    }
    return NULL;
}
int main(void) {
    alarm(10);
    owner=pthread_self();
    g.v=&v;
    g.api.poll=mock_poll;
    g.api.create_fence=global_request;
    g.api.context_create_fence=local_request;
    CHECK(hv3_fences_init(&g)==0);
    Hv3Header global={H3_OK,1,UINT64_MAX,1234,0};
    Hv3Header local={H3_OK,3,UINT64_MAX,7,53};
    reset();
    hv3_poll(&g);
    CHECK(!polls);
    submit(0,local,1);
    uint64_t a=last_local;
    submit(27,global,0);
    uint32_t b=last_global;
    submit(28,local,0);
    uint64_t c=last_local;
    submit(29,global,0);
    CHECK(a!=c && b!=last_global);
    hv3_context_fence(&g,8,53,a);
    hv3_context_fence(&g,7,54,a);
    hv3_fence(&g,last_global+999);
    hv3_poll(&g);
    CHECK(!index_of(USED)&&!interrupts);
    /* A merged global notification leaves both per-context fences pending. */
    poll_token=last_global;
    hv3_poll(&g);
    CHECK(index_of(USED)==2 && interrupts==1 && v.isr==1);
    expect(0,27,global,0);
    expect(1,29,global,0);
    hv3_fence(&g,b);
    hv3_context_fence(&g,7,53,a);
    CHECK(index_of(USED)==2);
    hv3_poll(&g);
    expect(2,0,local,1);
    hv3_cancel_context(&g,7);
    hv3_poll(&g);
    Hv3Header error=local; error.op=H3_CTX;
    expect(3,28,error,0);
    hv3_context_fence(&g,7,53,c);
    hv3_poll(&g);
    CHECK(index_of(USED)==4 && interrupts==3 && !hv3_fences_pending(&g));

    /* Reset, reuse the same queue and guest fence IDs, then inject late callbacks. */
    submit(2,local,0); a=last_local;
    submit(3,global,0); b=last_global;
    reset();
    submit(2,local,0); submit(3,global,0);
    CHECK(a!=last_local && b!=last_global);
    hv3_context_fence(&g,7,53,a); hv3_fence(&g,b);
    hv3_poll(&g);
    CHECK(!interrupts && !index_of(USED));
    hv3_context_fence(&g,7,53,last_local); hv3_fence(&g,last_global);
    hv3_poll(&g);
    expect(0,2,local,0); expect(1,3,global,0);
    CHECK(interrupts==1 && !hv3_fences_pending(&g));
    submit(4,global,0);
    v.q[0].used+=1024;
    hv3_fence(&g,last_global); hv3_poll(&g);
    CHECK(index_of(USED)==2 && !index_of(USED+1024) && interrupts==1 && !hv3_fences_pending(&g));

    reset();
    HvVirtqElem elem=take(0,0);
    Hv3Header bad=local;
    bad.flags=0; CHECK(hv3_defer(&g,&elem,&bad)==0);
    bad=local; bad.op=H3_PARAM; CHECK(hv3_defer(&g,&elem,&bad)==0);
    bad=local; bad.ring=64; CHECK(hv3_defer(&g,&elem,&bad)<0);
    bad=local; bad.ctx=9; CHECK(hv3_defer(&g,&elem,&bad)<0);
    elem.seg[0].len=23; CHECK(hv3_defer(&g,&elem,&local)<0);
    elem.seg[0].len=24;
    synchronous=1; fail=1;
    CHECK(hv3_defer(&g,&elem,&local)<0);
    CHECK(!hv3_fences_pending(&g));
    fail=0;
    CHECK(hv3_defer(&g,&elem,&local)==1);
    CHECK(!index_of(USED)); hv3_poll(&g);
    expect(0,0,local,0);
    synchronous=0;

    msix=1;
    g.notify_ready=notify_ready;
    g.contexts[7].cap=7;
    uint64_t tokens[N];
    for (int pass=0;pass<2;pass++) {
        reset();
        uint16_t base=UINT16_MAX-7;
        memcpy(ram+USED+2,&base,2);
        for(unsigned i=0;i<N;i++){
            local.ring=i;
            submit(i,local,0);
            tokens[i]=last_local;
        }
        CHECK(hv3_async_only(&g));
        unsigned before=polls;
        wakeups=0;
        pthread_t worker;
        CHECK(!pthread_create(&worker,NULL,signal_thread,tokens));
        if(pass==0)hv3_fences_reset(&g);
        CHECK(!pthread_join(worker,NULL));
        CHECK(index_of(USED)==base && !interrupts);
        hv3_poll(&g);
        if(pass==0) {
            CHECK(!hv3_fences_pending(&g) && index_of(USED)==base);
            continue;
        }
        CHECK(index_of(USED)==(uint16_t)(base+N) && interrupts==1);
        CHECK(polls==before && wakeups==N);
        for(unsigned i=0;i<N;i++){
            local.ring=i;
            expect((uint16_t)(base+i),i,local,0);
        }
    }
    hv3_fences_close(&g);
    CHECK(!hv3_fences_pending(&g));
    printf("WDDM fences: %u checks passed, software queue tests only\n",checks);
    return 0;
}
