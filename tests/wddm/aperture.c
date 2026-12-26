// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise PCI shared-memory lifetimes with no renderer, driver or disk.
   TEST_CPU additionally exercises the production ARM memory helpers. */
#include "gpu3d.h"
#include "gpu_memory.h"
#ifdef TEST_CPU
#include "memop.h"
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr,"aperture.c:%d: %s\n", __LINE__, #c); abort(); } } while (0)
enum { PAGE = 4096, THREADS = 4, ROUNDS = 512 };
static const uint64_t bar = UINT64_C(0x8000000000);
static HvMachine machine;
static HvVirtio virtio;
static Hv3 gpu;
static _Alignas(16384) unsigned char data[8 * PAGE];

static void mapping_checks(void) {
    HvMachine *m = &machine;
    HvGpuPin pin = {0};
    unsigned char sample[48], out[48];
    for (size_t i=0; i<sizeof sample; ++i) sample[i]=(unsigned char)(i+1);
    CHECK(!hv_gpu_contains(m,bar));
    CHECK(!hv3_aperture_init(&gpu));
    CHECK(hv3_aperture_init(&gpu));
    hv_gpu_bar_update(m,bar+PAGE,1);
    CHECK(!hv_gpu_contains(m,bar+PAGE));
    hv_gpu_bar_update(m,bar,1);
    CHECK(!hv_gpu_contains(m,bar-1));
    CHECK(hv_gpu_contains(m,bar));
    CHECK(hv_gpu_contains(m,bar+H3_BAR_SIZE-1));
    CHECK(!hv_gpu_contains(m,bar+H3_BAR_SIZE));
    CHECK(!hv_gpu_xfer(m,bar-1,out,sizeof out,0));
    CHECK(hv_gpu_xfer(m,bar,out,sizeof out,0)==-1);
    CHECK(hv3_aperture_map(&gpu,1,0,data,0));
    CHECK(hv3_aperture_map(&gpu,1,1,data,PAGE));
    CHECK(hv3_aperture_map(&gpu,1,0,data+1,PAGE));
    CHECK(hv3_aperture_map(&gpu,0,0,data,PAGE));
    CHECK(hv3_aperture_map(&gpu,1,H3_BAR_SIZE-PAGE,data,PAGE+1));
    CHECK(!hv3_aperture_map(&gpu,1,0,data+4*PAGE,PAGE));
    CHECK(hv3_aperture_map(&gpu,1,PAGE,data,PAGE));
    CHECK(hv3_aperture_map(&gpu,2,0,data,PAGE));
    CHECK(!hv_gpu_pin(m,bar+PAGE-16,17,&pin) && !pin.owner);
    CHECK(hv_gpu_pin(m,bar+PAGE-16,16,&pin)==data+5*PAGE-16);
    hv_gpu_unpin(&pin);
    CHECK(!pin.owner);
    memset(out,0xa7,sizeof out);
    uint64_t split=bar+PAGE-16;
    CHECK(hv_gpu_xfer(m,split,sample,sizeof sample,1)==-1);
    CHECK(!memcmp(data+5*PAGE-16,(unsigned char[16]){0},16));
    CHECK(hv_gpu_xfer(m,split,out,sizeof out,0)==-1);
    for (size_t i=0; i<sizeof out; ++i) CHECK(out[i]==0xa7);
    CHECK(!hv3_aperture_map(&gpu,2,PAGE,data,32));
    CHECK(!hv_gpu_pin(m,bar+PAGE+31,2,&pin));
    CHECK(hv_gpu_xfer(m,bar+PAGE+1,sample,32,1)==-1);
    CHECK(hv_gpu_xfer(m,split,sample,sizeof sample,1)==1);
    CHECK(!memcmp(data+5*PAGE-16,sample,16));
    CHECK(!memcmp(data,sample+16,32) && data[32]==0 && data[5*PAGE]==0);
    CHECK(hv_gpu_xfer(m,split,out,sizeof out,0)==1 && !memcmp(out,sample,sizeof out));
    hv_gpu_bar_update(m,bar+H3_BAR_SIZE,1);
    CHECK(!hv_gpu_contains(m,bar));
    CHECK(hv_gpu_xfer(m,split+H3_BAR_SIZE,out,sizeof out,0)==1 && !memcmp(out,sample,sizeof out));
    hv_gpu_bar_update(m,bar,0);
    CHECK(!hv_gpu_pin(m,split,4,&pin));
    hv_gpu_bar_update(m,bar,1);
    hv3_aperture_unmap(&gpu,1);
    hv3_aperture_unmap(&gpu,2);
    CHECK(!hv3_aperture_map(&gpu,3,H3_BAR_SIZE-PAGE,data,PAGE));
    CHECK(hv_gpu_xfer(m,bar+H3_BAR_SIZE-1,sample,1,1)==1 && data[PAGE-1]==sample[0]);
    CHECK(hv_gpu_xfer(m,bar+H3_BAR_SIZE-1,sample,2,1)==-1);
    hv3_aperture_unmap(&gpu,3);
}

#ifdef TEST_CPU
static HvCpu cpu;
static void cpu_checks(void) {
    hv_cpu_reset(&cpu,&machine);
    CHECK(!hv3_aperture_map(&gpu,1,0,data+4*PAGE,PAGE));
    CHECK(!hv3_aperture_map(&gpu,2,PAGE,data,PAGE));
    CHECK(!hv_phys_ptr(&machine,bar,8));
    cpu.x[0]=bar+PAGE-16;
    cpu.v[2]=123;cpu.v[3]=987;
    CHECK(!hv_mem_emulate(&cpu,0xad000c02u,0x8000)); /* stp q2,q3,[x0] */
    cpu.v[2]=cpu.v[3]=0;
    CHECK(!hv_mem_emulate(&cpu,0xad400c02u,0x8004)); /* ldp q2,q3,[x0] */
    CHECK(cpu.v[2]==123 && cpu.v[3]==987);
    uint64_t pair[2]={11,17};
    cpu.x[0]=bar;
    CHECK(!hv_phys_write(&machine,bar,pair,sizeof pair));
    cpu.x[1]=5;
    CHECK(!hv_mem_emulate(&cpu,0xf8e10002u,0x8008) && cpu.x[2]==11); /* ldaddal */
    cpu.x[2]=16;cpu.x[3]=42;
    CHECK(!hv_mem_emulate(&cpu,0xc8e2fc03u,0x800c) && cpu.x[2]==16); /* casal */
    CHECK(!hv_mem_emulate(&cpu,0xc85ffc02u,0x8010) && cpu.x[2]==42); /* ldaxr */
    cpu.x[3]=43;
    CHECK(!hv_mem_emulate(&cpu,0xc804fc03u,0x8014) && cpu.x[4]==0); /* stlxr */
    cpu.x[2]=43;cpu.x[3]=17;cpu.x[4]=19;cpu.x[5]=23;
    CHECK(!hv_mem_emulate(&cpu,0x4862fc04u,0x8018)); /* caspal */
    CHECK(!hv_phys_read(&machine,bar,pair,sizeof pair) && pair[0]==19 && pair[1]==23);
    hv3_aperture_unmap(&gpu,1);
    CHECK(hv_phys_read(&machine,bar,pair,8));
    CHECK(!hv3_aperture_map(&gpu,1,0,data+2*PAGE,PAGE));
    CHECK(!hv_mem_emulate(&cpu,0xf8e10002u,0x801c) && cpu.x[2]==0);
    CHECK(!hv_phys_read(&machine,bar,pair,8) && pair[0]==5);
    memcpy(pair,data+4*PAGE,sizeof pair);
    CHECK(pair[0]==19 && pair[1]==23);
    hv3_aperture_unmap(&gpu,1);
    hv3_aperture_unmap(&gpu,2);
    puts("GPU BAR CPU helpers passed: vector, atomic, exclusive, paired CAS and remap");
}
#endif

static atomic_uint ready, stop;
static void *reader(void *unused) {
    (void)unused;
    unsigned char image[128];
    unsigned started=0;
    for (int i=0; i<40000 && !atomic_load(&stop); ++i) {
        int rc=hv_gpu_xfer(&machine,bar+PAGE-64,image,sizeof image,0);
        CHECK(rc==1 || rc==-1 || rc==0);
        if (rc==1) {
            CHECK(image[0]==0x12 || image[0]==0x34);
            for (unsigned j=1; j<sizeof image; ++j) CHECK(image[j]==image[0]);
            if (!started) {started=1;atomic_fetch_add(&ready,1);}
        }
        HvGpuPin pin;
        uint8_t *ptr=hv_gpu_pin(&machine,bar+32,32,&pin);
        if (ptr) {
            uint8_t value=ptr[0];
            CHECK(value==0x12 || value==0x34);
            for (unsigned j=1; j<32; ++j) CHECK(ptr[j]==value);
            hv_gpu_unpin(&pin);
        }
        if (!(i%32)) sched_yield();
    }
    CHECK(started);
    return NULL;
}

static void concurrent_checks(void) {
    pthread_t readers[THREADS];
    memset(data,0x12,2*PAGE);
    CHECK(!hv3_aperture_map(&gpu,1,0,data,2*PAGE));
    for (int i=0;i<THREADS;i++) CHECK(!pthread_create(&readers[i],NULL,reader,NULL));
    while (atomic_load(&ready)!=THREADS) sched_yield();
    unsigned current=0;
    for (int i=0;i<ROUNDS;i++) {
        if (!(i%64)) {
            hv3_aperture_close(&gpu);
            CHECK(!hv3_aperture_init(&gpu));
            hv_gpu_bar_update(&machine,bar,1);
        } else hv3_aperture_unmap(&gpu,1);
        /* Once unmap returns, no pin may observe the retired allocation. */
        memset(data+current,0xed,2*PAGE);
        current^=4*PAGE;
        memset(data+current,current?0x34:0x12,2*PAGE);
        CHECK(!hv3_aperture_map(&gpu,1,0,data+current,2*PAGE));
        sched_yield();
    }
    atomic_store(&stop,1);
    for (int i=0;i<THREADS;i++) CHECK(!pthread_join(readers[i],NULL));
}

int main(void) {
#ifdef TEST_CPU
    CHECK(!hv_machine_init(&machine,4u<<20));
#endif
    virtio.m=&machine;
    gpu.v=&virtio;
    mapping_checks();
#ifdef TEST_CPU
    cpu_checks();
#endif
    concurrent_checks();
    hv3_aperture_close(&gpu);
    CHECK(!hv_gpu_contains(&machine,bar));
#ifdef TEST_CPU
    hv_machine_free(&machine);
#endif
    printf("GPU aperture checks passed with %d readers and %d remaps\n",THREADS,ROUNDS);
    return 0;
}
