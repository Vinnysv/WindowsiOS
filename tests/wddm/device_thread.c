// SPDX-License-Identifier: GPL-2.0-or-later
/* The GPU device with its own thread for commands: a driver with many of them
   out at once, a renderer that finishes in its own order and time, screen
   changes and resets in the middle of it all. */
#define main device_main
#include "device.c"
#undef main
#include <time.h>
#include <unistd.h>

enum { RING=64, SLOTS=16, RDESC=0x1000, RAVAIL=0x1400, RUSED=0x1800, RBODY=0x2000, RSTRIDE=2048, ROUNDS=60, EACH=60 };
#define PLAIN __attribute__((no_sanitize("thread"),noinline)) /* the ring's fences are not ones the checker knows */

static void nap(long us) { nanosleep(&(struct timespec){0,us*1000},NULL); }
static uint64_t draw(uint64_t *s) { *s^=*s<<13;*s^=*s>>7;*s^=*s<<17;return *s>>9; }

/* Renderer side: tickets are signalled later, out of order, by its own thread. */
static pthread_mutex_t ticket_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tickets[4096];
static unsigned ntickets;
static int over;
static int later(uint32_t id,uint32_t flags,uint32_t ring,uint64_t cookie) {
    CHECK(id==52 && !flags && cookie && ring<64);
    if (ring==63) { hv3_context_fence(active,id,ring,cookie); return 0; } /* at once, from within the call */
    pthread_mutex_lock(&ticket_lock);
    CHECK(ntickets<4096);
    tickets[ntickets++]=cookie|(uint64_t)ring<<56;
    pthread_mutex_unlock(&ticket_lock);
    return 0;
}
static void *renderer(void *unused) {
    uint64_t s=99;
    while (!__atomic_load_n(&over,__ATOMIC_ACQUIRE)) {
        uint64_t t=0;
        pthread_mutex_lock(&ticket_lock);
        if (ntickets) {
            unsigned k=draw(&s)%ntickets;
            t=tickets[k];tickets[k]=tickets[--ntickets];
        }
        pthread_mutex_unlock(&ticket_lock);
        if (t) hv3_context_fence(active,52,t>>56,t&(~0ull>>8));
        else nap(20);
        if (!(draw(&s)&15)) nap(draw(&s)%200);
    }
    return unused;
}
/* A command that lasts until input has had its turn with the device lock. */
static int slow_state;
static int slow_ctx(uint32_t id,uint32_t flags,uint32_t n,const char *s) {
    CHECK(id && flags && n && s);
    if (id==77) {
        __atomic_store_n(&slow_state,1,__ATOMIC_RELEASE);
        for (int i=0;i<5000 && __atomic_load_n(&slow_state,__ATOMIC_ACQUIRE)!=2;i++) nap(1000);
        CHECK(__atomic_load_n(&slow_state,__ATOMIC_ACQUIRE)==2);
    }
    return 0;
}
static int run_submit(void *data,int id,int words) { CHECK(id==52 && words==1 && data);return 0; }

/* Driver side. Everything a CPU does to the device is under its lock. */
static uint32_t in(unsigned off) { hv_dev_lock(&vm);uint32_t x=read_bar(off);hv_dev_unlock(&vm);return x; }
static void out(unsigned off,uint64_t x,unsigned bytes) { hv_dev_lock(&vm);v->pci.bar_write(&v->pci,4,off,x,bytes);hv_dev_unlock(&vm); }
static uint16_t made,reaped;
static uint32_t want[SLOTS];
static uint64_t want_fence[SLOTS];
static unsigned busy;

PLAIN static void clear_ring(void) { for (unsigned i=0;i<sizeof mem;i++) ((volatile unsigned char*)mem)[i]=0; }
static void bring_up(void) {
    clear_ring();
    made=reaped=0;busy=0;
    out(0x14,3,1);
    out(8,1,4);out(12,1,4);out(8,0,4);out(12,27,4);out(0x14,11,1);
    for (int q=0;q<2;q++) {
        out(0x16,q,2);out(0x18,RING,2);
        out(0x20,RDESC+q*0x9000,8);out(0x28,RAVAIL+q*0x9000,8);out(0x30,RUSED+q*0x9000,8);out(0x1c,1,2);
    }
    out(0x14,15,1);
}
PLAIN static void send(unsigned slot,const Hv3Header *h,const uint32_t *body,unsigned n,uint32_t reply) {
    CHECK(!(busy>>slot&1));
    unsigned at=RBODY+slot*RSTRIDE;
    volatile unsigned char *p=mem+at;
    for (unsigned i=0;i<sizeof *h;i++) p[i]=((const unsigned char*)h)[i];
    for (unsigned i=0;i<n*4;i++) p[sizeof *h+i]=((const unsigned char*)body)[i];
    for (unsigned i=512;i<512+24;i++) p[i]=0xcc;
    struct Desc {uint64_t addr;uint32_t bytes;uint16_t flags,next;};
    volatile struct Desc *d=(void*)(mem+RDESC);
    d[slot*2]=(struct Desc){at,sizeof *h+n*4,1,(uint16_t)(slot*2+1)};
    d[slot*2+1]=(struct Desc){at+512,1200,2,0};
    volatile uint16_t *avail=(void*)(mem+RAVAIL);
    avail[2+made%RING]=(uint16_t)(slot*2);
    __atomic_store_n((uint16_t*)avail+1,++made,__ATOMIC_RELEASE);
    busy|=1u<<slot;want[slot]=reply;want_fence[slot]=h->flags&1?h->fence:0;
    out(0x3000,0,2);
}
/* Reap after an interrupt only: a lost one ends in the alarm. */
static unsigned config_events;
PLAIN static uint16_t used_index(void) {
    uint16_t x=*(volatile uint16_t*)(mem+RUSED+2);
#ifdef __aarch64__
    __asm__ volatile("dmb ishld" ::: "memory");
#endif
    return x;
}
PLAIN static unsigned reap(void) {
    hv_dev_lock(&vm);
    int raised=irq;
    uint32_t isr=raised?read_bar(0x1000):0;
    if (isr&2) { v->pci.bar_write(&v->pci,4,0x2004,1,4);config_events++; }
    hv_dev_unlock(&vm);
    CHECK(!raised || isr);
    if (!(isr&1)) return 0;
    unsigned n=0;
    while (used_index()!=reaped) {
        volatile uint32_t *e=(void*)(mem+RUSED+4+8*(reaped%RING));
        unsigned slot=e[0]/2;
        CHECK(!(e[0]&1) && slot<SLOTS && (busy>>slot&1));
        unsigned at=RBODY+slot*RSTRIDE+512;
        CHECK(*(volatile uint32_t*)(mem+at)==want[slot]);
        if (want_fence[slot]) CHECK(*(volatile uint64_t*)(mem+at+8)==want_fence[slot]);
        if (want[slot]==0x1104) { /* one screen or the other, never half of each */
            unsigned sum=0;
            for (int i=0;i<128;i++) sum+=((volatile unsigned char*)mem)[at+32+i];
            CHECK(!(sum&255));
        }
        busy&=~(1u<<slot);
        reaped++;n++;
    }
    return n;
}
static void settle(void) { while (busy) if (!reap()) nap(50); }
static unsigned vacant(void) {
    while (busy==(1u<<SLOTS)-1) if (!reap()) nap(20);
    return (unsigned)__builtin_ctz(~busy);
}
static void context(uint32_t id) {
    uint32_t args[18]={4,7,0x74736574};
    send(vacant(),&(Hv3Header){.op=0x200,.ctx=id},args,18,H3_OK);
}

int main(void) {
    alarm(50);
    vm.main_ram=&vm.ram[0];vm.nram=1;vm.ram[0]=(HvRam){.host=mem,.size=sizeof mem};
    CHECK(!pthread_mutex_init(&fb.mu,NULL));
    setenv("HV_WINDOWS_3D","1",1);
    unsetenv("HV_GPU_THREAD");
    missing_cap=0;attach();
    CHECK(hv_virtio_gpu_status(v)==3);
    active->notify_ready=wake_owner;
    active->api.context_create_fence=later;
    active->api.context_create_with_flags=slow_ctx;
    active->api.submit_cmd=run_submit;
    pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,renderer,NULL));
    bring_up();

    /* The doorbell returns, and the lock is free, while a command runs. */
    context(77);
    while (__atomic_load_n(&slow_state,__ATOMIC_ACQUIRE)!=1) nap(100);
    hv_dev_lock(&vm);
    hv_virtio_gpu_set_output(1920,1080);
    hv_virtio_gpu_poll(v); /* waits its turn */
    CHECK(!irq);
    hv_dev_unlock(&vm);
    __atomic_store_n(&slow_state,2,__ATOMIC_RELEASE);
    settle();
    hv_dev_lock(&vm);hv_virtio_gpu_poll(v);CHECK(irq);hv_dev_unlock(&vm);
    reap();
    CHECK(config_events==1);

    uint64_t s=4242,serial=1,sent=0,resets=0,lost=0;
    for (int round=0;round<ROUNDS;round++) {
        context(52);settle();
        for (int i=0;i<EACH;i++) {
            unsigned slot=vacant(),what=draw(&s)%16;
            if (what<11) {
                uint32_t ring=draw(&s)%4?draw(&s)%8:63;
                serial++;
                send(slot,&(Hv3Header){0x207,3,serial<<20|7,52,ring},(uint32_t[]){4,0,(uint32_t)serial},3,H3_OK);
            } else if (what<13) send(slot,&(Hv3Header){.op=0x10a},(uint32_t[]){0,0},2,0x1104);
            else if (what<14) send(slot,&(Hv3Header){.op=0x100},NULL,0,0x1101);
            else if (what<15) send(slot,&(Hv3Header){.op=0x207,.ctx=99},(uint32_t[]){0,0},2,H3_CTX);
            else {
                hv_dev_lock(&vm);
                hv_virtio_gpu_set_output(draw(&s)&1?1920:2560,1080);
                hv_virtio_gpu_poll(v);
                hv_dev_unlock(&vm);
                continue;
            }
            sent++;
            if (!(draw(&s)&3)) reap();
            if (!(draw(&s)&7)) out(0x3004,1,2); /* the cursor's queue, empty */
        }
        if (round%3) {
            settle();
            send(vacant(),&(Hv3Header){.op=0x201,.ctx=52},NULL,0,H3_OK);
            settle();
        } else {
            /* The driver goes away with work out. Nothing comes back for it,
               not even an interrupt, whatever the thread was in the middle of. */
            lost+=(unsigned)__builtin_popcount(busy);
            out(0x14,0,1);
            CHECK(!in(0x14));
            hv_dev_lock(&vm);CHECK(!irq);hv_dev_unlock(&vm);
            clear_ring();
            nap(300);
            hv_dev_lock(&vm);CHECK(!irq && !read_bar(0x1000));hv_dev_unlock(&vm);
            CHECK(!word_at(RUSED+2));
            resets++;
            bring_up();
        }
    }
    CHECK(sent>1000 && resets && lost);
    context(52);
    for (int i=0;i<8;i++) send(vacant(),&(Hv3Header){0x207,3,serial++,52,1},(uint32_t[]){4,0,1},3,H3_OK);
    __atomic_store_n(&over,1,__ATOMIC_RELEASE);
    pthread_join(thread,NULL);
    close_device(); /* with work out */
    printf("WDDM device thread: %d checks, %llu commands, %llu resets with %llu out, passed\n",(int)checks,
           (unsigned long long)sent,(unsigned long long)resets,(unsigned long long)lost);
    return 0;
}
