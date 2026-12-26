// SPDX-License-Identifier: GPL-2.0-or-later
/* Run ordinary Windows ARM64 instruction shapes in translated EL0 code.
   A single guest address keeps its page-table entry across BAR map changes.
   No renderer, GPU, or user data is required for these CPU-side checks. */
#include "harness.h"
#include "mmu.h"
#include "gpu_memory.h"
#include "gpu3d.h"
#include "memop.h"

__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    ".global ap_read, ap_write, ap_wide, ap_add, ap_cas, ap_pair, ap_excl, ap_done\n"
    "ap_read: ldr x6,[x0]\n"
    "b ap_done\n"
    "ap_write: str x15,[x0]\n"
    "b ap_done\n"
    "ap_wide: ldr q1,[x0],#16\n"
    "str q1,[x0],#16\n"
    "b ap_done\n"
    "ap_add: ldaddal x1,x2,[x0]\n"
    "b ap_done\n"
    "ap_cas: casal x2,x3,[x0]\n"
    "b ap_done\n"
    "ap_pair: caspal x2,x3,x4,x5,[x0]\n"
    "b ap_done\n"
    "ap_excl: ldaxr x2,[x0]\n"
    "add x2,x2,#7\n"
    "stlxr w3,x2,[x0]\n"
    "cbnz w3,ap_excl\n"
    "b ap_done\n"
    ".global ap_upload,ap_download\n"
    "ap_upload: stp q0,q1,[x0],#32\n"
    "stp q2,q3,[x0],#32\n"
    "stp q4,q5,[x0],#32\n"
    "stp q6,q7,[x0],#32\n"
    "b ap_done\n"
    "ap_download: ldp q0,q1,[x0]\n"
    "ldp q2,q3,[x0,#32]\n"
    "ldp q4,q5,[x0,#64]\n"
    "ldp q6,q7,[x0,#96]\n"
    "b ap_done\n"
    "ap_done: nop\n"
    ".popsection\n");

extern const char ap_read[], ap_write[], ap_wide[], ap_add[], ap_cas[], ap_pair[], ap_excl[], ap_done[];
extern const unsigned char ap_upload[],ap_download[];
enum { PAGE=4096, PA=0x100000, CODE=0x10000, DATA=0x20000, OFFSET=3*PAGE };
#define BAR UINT64_C(0x8000000000)
#define PC(sym) (CODE + (uintptr_t)(sym) - (uintptr_t)ap_read)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "aperture test line %d failed: %s\n", __LINE__, #x); return 1; } } while(0)
static HvMachine m;
static HvCpu cpu;
static HvVirtio v;
static Hv3 gpu;
static _Alignas(16384) unsigned char ram[8*PAGE];
static _Alignas(16384) uint64_t pages[3][PAGE/8];
static unsigned runs;

static void setup(void) {
    hv_cpu_reset(&cpu,&m);
    cpu.el=cpu.spsel=0;
    cpu.cpacr_el1=3u<<20;
    cpu.ttbr0_el1=PA;
    cpu.tcr_el1=25 | 1u<<23 | 5ull<<32;
    cpu.mair_el1=0xff;
    cpu.sctlr_el1|=1;
    cpu.sp=0x30000;
}

/* Successful reruns deliberately keep CPU state and translation caches. */
static int execute(uint64_t pc, uint64_t va, int fault, int write) {
    ++runs;
    cpu.pc=pc;
    cpu.x[0]=va;
    cpu.nzcv=0xa0000000;
    CHECK(hv_run(&cpu)==HV_EXIT_HALT);
    if (fault) {
        CHECK(cpu.pc==0x400 && cpu.elr_el1==pc && cpu.far_el1==va);
        CHECK(cpu.esr_el1==(0x92000000u | ((unsigned)write<<6) | (unsigned)fault));
    } else {
        CHECK(cpu.pc==PC(ap_done) && !cpu.esr_el1 && cpu.el==0);
        CHECK(cpu.nzcv==0xa0000000);
    }
    for (unsigned i=DATA/PAGE;i<=DATA/PAGE+1;i++) {
        const HvTlbEntry *entry=hv_tlb_ent(&cpu,i,0);
        CHECK(entry->read_tag==HV_TLB_INVALID && entry->write_tag==HV_TLB_INVALID);
        if (hv_dense_reads()) CHECK(cpu.tlb_read[i].read_tag==HV_TLB_INVALID);
    }
    return 0;
}

int main(void) {
    CHECK(!hv_machine_init(&m,4<<20));
    CHECK(!hv_machine_add_ram(&m,PA,sizeof ram,ram,0));
    m.stop_pc=PC(ap_done);
    m.stop_pc2=0x400;
    CHECK(m.stop_pc+4<=CODE+PAGE);
    memcpy(ram+4*PAGE,ap_read,m.stop_pc-CODE+4);
    uint64_t *root=(void*)ram,*mid=(void*)(ram+PAGE),*leaf=(void*)(ram+2*PAGE);
    root[0]=(PA+PAGE)|3;
    mid[0]=(PA+2*PAGE)|3;
    leaf[CODE/PAGE]=(PA+4*PAGE)|0x4c3;
    for (unsigned i=0;i<2;i++)
        leaf[DATA/PAGE+i]=(BAR+OFFSET+i*PAGE)|0x443|(UINT64_C(1)<<54);
    v.m=&m;
    gpu.v=&v;
    CHECK(!hv3_aperture_init(&gpu));
    hv_gpu_bar_update(&m,BAR,1);
    CHECK(!hv3_aperture_map(&gpu,2,OFFSET+PAGE,pages[2],PAGE));
    setup();
    for (unsigned i=0;i<24;i++) {
        uint64_t *p=pages[i&1],*old=pages[(i+1)&1];
        uint64_t seed=UINT64_C(0x1234567812340000)+i;
        old[0]=~seed;
        p[0]=seed;
        CHECK(!hv3_aperture_map(&gpu,1,OFFSET,p,PAGE));
        unsigned char fixture[128];
        for (unsigned j=0;j<128;j++) fixture[j]=(unsigned char)(i*17+j);
        memcpy(cpu.v,fixture,128);
        cpu.x[0]=DATA+192;
        CHECK(hv_gpu_vector_burst(&cpu,ap_upload,4) && cpu.x[0]==DATA+320);
        CHECK(!memcmp((uint8_t *)p+192,fixture,128));
        memset(cpu.v,0,128);
        cpu.x[0]=DATA+192;
        CHECK(hv_gpu_vector_burst(&cpu,ap_download,4) && !memcmp(cpu.v,fixture,128));
        cpu.x[0]=DATA+PAGE-96;
        CHECK(!hv_gpu_vector_burst(&cpu,ap_upload,4) && cpu.x[0]==DATA+PAGE-96);
        CHECK(!execute(PC(ap_upload),DATA+320,0,1) && cpu.x[0]==DATA+448);
        memset(cpu.v,0,128);
        CHECK(!execute(PC(ap_download),DATA+320,0,0) && !memcmp(cpu.v,fixture,128));
        CHECK(!execute(PC(ap_read),DATA,0,0) && cpu.x[6]==seed);
        cpu.x[15]=seed+1;
        CHECK(!execute(PC(ap_write),DATA,0,1) && p[0]==seed+1);
        cpu.x[1]=3;
        CHECK(!execute(PC(ap_add),DATA,0,1) && cpu.x[2]==seed+1 && p[0]==seed+4);
        cpu.x[2]=seed;cpu.x[3]=seed+5;
        CHECK(!execute(PC(ap_cas),DATA,0,1) && cpu.x[2]==seed+4 && p[0]==seed+4);
        CHECK(!execute(PC(ap_cas),DATA,0,1) && cpu.x[2]==seed+4 && p[0]==seed+5);
        p[1]=seed+6;
        cpu.x[2]=p[0];cpu.x[3]=p[1];cpu.x[4]=seed+7;cpu.x[5]=seed+8;
        CHECK(!execute(PC(ap_pair),DATA,0,1) && p[0]==seed+7 && p[1]==seed+8);
        CHECK(!execute(PC(ap_excl),DATA,0,1) && !cpu.x[3] && p[0]==seed+14);
        /* A Q-register access across two distinct renderer allocations. */
        p[PAGE/8-1]=seed+15;
        pages[2][0]=seed+16;
        CHECK(!execute(PC(ap_wide),DATA+PAGE-8,0,0));
        CHECK(cpu.x[0]==DATA+PAGE+24 && pages[2][1]==seed+15 && pages[2][2]==seed+16);
        CHECK(old[0]==~seed);
        hv3_aperture_unmap(&gpu,1);
    }
    /* Unmapping makes both scalar and atomic operations fault precisely.
       Reusing the same physical offset must not revive the old host pointer. */
    uint64_t before=pages[1][0];
    const uint64_t entries[]={PC(ap_read),PC(ap_write),PC(ap_add),PC(ap_pair)};
    for (unsigned i=0;i<sizeof entries/sizeof *entries;i++) {
        CHECK(!execute(entries[i],DATA,HV_FSC_EXTERNAL,i!=0));
        CHECK(pages[1][0]==before);
        setup();
    }
    CHECK(!hv3_aperture_map(&gpu,1,OFFSET,pages[1],PAGE));
    CHECK(!execute(PC(ap_read),DATA,0,0) && cpu.x[6]==before);
    CHECK(!execute(PC(ap_add),DATA+1,HV_FSC_ALIGNMENT,1));
    setup();
    leaf[DATA/PAGE]|=128; /* guest page now read-only */
    CHECK(!execute(PC(ap_write),DATA,HV_FSC_PERMISSION(3),1));
    setup();
    CHECK(!execute(PC(ap_add),DATA,HV_FSC_PERMISSION(3),1) && pages[1][0]==before);
    hv3_aperture_close(&gpu);
    CHECK(!hv_gpu_contains(&m,BAR+OFFSET));
    hv_machine_free(&m);
    printf("GPU aperture EL0: %u JIT runs including 24 remaps, split SIMD, LSE, LL/SC and precise faults passed\n",runs);
    return 0;
}
