// SPDX-License-Identifier: GPL-2.0-or-later
// Queue-level DMA tests. The fixture creates only a private temporary file.
#include "dispatch.h"
#include "nvme_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { SECTOR=512, PG=4096, LIST=0x10000, DATA=0x40000, WINDOW=4<<20,
       TEXT=6<<20, OFF=8*PG, DISK=4<<20, MAX_XFER=2<<20 };
static NvFixture f;
static HvCpu cpu;
static unsigned char image[MAX_XFER], expected[WINDOW], verify[MAX_XFER];
static unsigned checks, direct;
#define REQUIRE(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr,"NVMe direct=%u line %d: %s\n",direct,__LINE__,#expr); exit(1); \
} } while (0)

static unsigned page_at(unsigned i, int scattered) {
    return (scattered ? (i*251+7)%1024 : i)*PG;
}

/* Construct the expected byte layout independently of the controller.
   For long fragmented transfers leave just two entries and a link in
   the first PRP list page to exercise both chaining and list offsets. */
static void transfer(unsigned bytes, unsigned offset, int scattered) {
    unsigned pages = (offset+bytes+PG-1)/PG;
    uint64_t p1 = NVF_PA + DATA + page_at(0,scattered) + offset;
    uint64_t p2 = pages == 2 ? NVF_PA + DATA + page_at(1,scattered) : 0;
    if (pages > 2) {
        unsigned list = LIST + (scattered ? PG-24 : 0);
        p2 = NVF_PA + list;
        for (unsigned i=1;i<pages;i++) {
            if (list == LIST+PG-8 && i+1<pages) {
                uint64_t next = NVF_PA + LIST + PG;
                memcpy(f.ram+list,&next,8);
                list+=8;
            }
            uint64_t entry = NVF_PA + DATA + page_at(i,scattered);
            memcpy(f.ram+list,&entry,8);
            list+=8;
        }
    }
    for (unsigned i=0;i<bytes;i++)
        image[i]=(unsigned char)(i*17u+(i>>9)*31u+(i>>16)+pages);
    memset(expected,0xa5,sizeof expected);
    for (unsigned i=0,at=0; i<pages; ++i) {
        unsigned start = i ? 0 : offset, n=PG-start;
        if (n>bytes-at) n=bytes-at;
        memcpy(expected+page_at(i,scattered)+start,image+at,n);
        at+=n;
    }
    uint64_t before = f.m.perf[HV_PERF_IO_DIRECT_BYTES];
    uint64_t rd=f.nv->rd_bytes, wr=f.nv->wr_bytes;
    memcpy(f.ram+DATA,expected,WINDOW);
    REQUIRE(!nvf_io(&f,1,OFF,bytes,p1,p2));
    REQUIRE(!nvf_io(&f,0,0,0,0,0));
    REQUIRE(pread(f.disk.fd,verify,bytes,f.disk.offset+OFF)==(ssize_t)bytes);
    REQUIRE(!memcmp(verify,image,bytes));
    memset(f.ram+DATA,0xa5,WINDOW);
    REQUIRE(!nvf_io(&f,2,OFF,bytes,p1,p2));
    REQUIRE(!memcmp(f.ram+DATA,expected,WINDOW));
    REQUIRE(f.nv->rd_bytes==rd+bytes && f.nv->wr_bytes==wr+bytes);
    REQUIRE(f.m.perf[HV_PERF_IO_DIRECT_BYTES]-before == (direct ? 2ull*bytes : 0));
}

static void errors(void) {
    uint64_t addr=NVF_PA+DATA;
    uint64_t rd=f.nv->rd_bytes,wr=f.nv->wr_bytes;
    REQUIRE(nvf_io(&f,2,DISK-SECTOR,PG,addr,0)==0x80);
    REQUIRE(nvf_io(&f,1,0,MAX_XFER+SECTOR,addr,0)==0x80);
    for (unsigned op=1; op<=8; op*=2) {
        if (op==4) continue;
        uint32_t cmd[16] = { [0]=op,[1]=1,[6]=(uint32_t)addr,[7]=(uint32_t)(addr>>32),
                             [11]=1u<<23 }; // sector number cannot be converted to bytes
        REQUIRE(nvf_submit(&f,1,cmd)==0x80);
    }
    REQUIRE(pread(f.disk.fd,image,PG,f.disk.offset+OFF)==PG);
    f.disk.readonly=1;
    memset(f.ram+DATA,0xf3,PG);
    REQUIRE(nvf_io(&f,1,OFF,PG,addr,0)==4);
    f.disk.readonly=0;
    REQUIRE(pread(f.disk.fd,verify,PG,f.disk.offset+OFF)==PG && !memcmp(image,verify,PG));
    REQUIRE(f.nv->rd_bytes==rd && f.nv->wr_bytes==wr);
    /* Reused destinations must preserve ordered buffered DMA semantics. */
    uint64_t before=f.m.perf[HV_PERF_IO_DIRECT_BYTES];
    REQUIRE(nvf_io(&f,2,OFF,2*PG,addr,addr)==0);
    REQUIRE(pread(f.disk.fd,verify,PG,f.disk.offset+OFF+PG)==PG && !memcmp(f.ram+DATA,verify,PG));
    REQUIRE(f.m.perf[HV_PERF_IO_DIRECT_BYTES]==before);
}

static void execute(unsigned expected_value) {
    cpu.pc=NVF_PA+TEXT;
    cpu.x[0]=0;
    REQUIRE(hv_run(&cpu)==HV_EXIT_HALT && cpu.pc==f.m.stop_pc && cpu.x[0]==expected_value);
}

/* Keep the same CPU and translation cache across the DMA. Check that a
   short host read reports failure and invalidates only the written pages. */
static void code_dma(void) {
    uint32_t mov1=0x52800020u,mov2=0x52800040u;
    HvRam *ram=f.m.main_ram;
    unsigned pg=TEXT>>HV_TLB_PAGE_BITS;
    hv_cpu_reset(&cpu,&f.m);
    cpu.el=cpu.spsel=0;
    f.m.stop_pc=NVF_PA+TEXT+4;
    memcpy(f.ram+TEXT,&mov1,4);
    execute(1);
    uint32_t gen=ram->page_gen[pg];
    REQUIRE(pwrite(f.disk.fd,&mov2,4,f.disk.offset)==4);
    REQUIRE(!nvf_io(&f,2,0,PG,NVF_PA+TEXT,0));
    REQUIRE(ram->page_gen[pg]==gen+1);
    execute(2);
    REQUIRE(pwrite(f.disk.fd,&mov1,4,f.disk.offset+PG)==4);
    REQUIRE(!ftruncate(f.disk.fd,f.disk.offset+PG+128));
    memset(f.ram+TEXT+128,0x56,PG-128);
    gen=ram->page_gen[pg];
    uint64_t rd=f.nv->rd_bytes;
    REQUIRE(nvf_io(&f,2,0,2*PG,NVF_PA+DATA,NVF_PA+TEXT)==4);
    REQUIRE(f.nv->rd_bytes==rd);
    REQUIRE(ram->page_gen[pg]==gen+direct);
    execute(direct ? 1 : 2);
    for (unsigned i=128;i<PG;i++) REQUIRE(f.ram[TEXT+i]==0x56);
}

int main(void) {
    for (direct=0;direct<=1;direct++) {
        REQUIRE(!setenv("HV_NVME_DIRECT",direct?"1":"0",1));
        REQUIRE(!nvf_init(&f,DISK));
        hv_knob[HV_K_FLUSH]=0;
        transfer(SECTOR,0,0);
        transfer(2*SECTOR,PG-SECTOR,1);
        transfer(4*PG,0,1);
        transfer(1<<20,0,0);
        transfer(1<<20,0,1);
        transfer(MAX_XFER,SECTOR,1);
        errors();
        /* Exercise repeated phase rollover, disable, and queue reuse. */
        for (int i=0;i<1025;i++) REQUIRE(!nvf_io(&f,2,0,PG,NVF_PA+DATA,0));
        REQUIRE(!nvf_reset(&f));
        hv_knob[HV_K_FLUSH]=1;
        transfer(8*PG,64,1);
        code_dma();
        nvf_close(&f);
    }
    printf("NVMe buffered and direct queue checks passed (%u assertions)\n",checks);
    return 0;
}
