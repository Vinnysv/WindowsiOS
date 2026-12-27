// SPDX-License-Identifier: GPL-2.0-or-later
// Queue-level DMA tests. The fixture creates only a private temporary file.
#include "dispatch.h"
#include "nvme_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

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

/* Many commands at once, through the window the guest uses. Another thread
   checks that the lock all devices share is free while a transfer runs: with
   it taken, a disk that is busy stops the mouse and the screen. */
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static int watch, held, seen, together, most;
static void *try_device_lock(void *unused) {
    (void)unused;
    int taken=pthread_mutex_trylock(&f.m.dev_mu);
    if (!taken) pthread_mutex_unlock(&f.m.dev_mu);
    return (void *)(intptr_t)taken;
}
int __real_hv_disk_iov(HvDisk *,uint64_t,const struct iovec *,int,int,uint64_t *);
int __wrap_hv_disk_iov(HvDisk *d,uint64_t off,const struct iovec *iov,int n,int wr,uint64_t *done) {
    if (watch) {
        int now=__atomic_add_fetch(&together,1,__ATOMIC_SEQ_CST),free_once=0;
        pthread_mutex_lock(&gate);
        if (now>most) most=now;
        seen++;
        pthread_mutex_unlock(&gate);
        for (int i=0;i<200 && !free_once;i++) { /* completions of others take it briefly */
            pthread_t t; void *taken;
            if (pthread_create(&t,NULL,try_device_lock,NULL)) abort();
            pthread_join(t,&taken);
            free_once=!taken;
        }
        if (!free_once) __atomic_add_fetch(&held,1,__ATOMIC_SEQ_CST);
        usleep(300);
    }
    int rc=__real_hv_disk_iov(d,off,iov,n,wr,done);
    if (watch) __atomic_sub_fetch(&together,1,__ATOMIC_SEQ_CST);
    return rc;
}

enum { BAR=0x20000000, SQ=3*PG, CQ=4*PG };
static void put_io(unsigned slot,unsigned cid,unsigned op,uint64_t off,unsigned len,uint64_t pa) {
    uint32_t cmd[16]={[0]=op|(cid<<16),[1]=1,[6]=(uint32_t)pa,[7]=(uint32_t)(pa>>32),
                      [10]=(uint32_t)(off>>9),[12]=len?len/512-1:0};
    memcpy(f.ram+SQ+slot*64,cmd,sizeof cmd);
}
static void ring(unsigned reg,uint32_t v) { REQUIRE(!hv_phys_write(&f.m,BAR+0x1000+reg*4,&v,4)); }

static void deep(int threads) {
    enum { N=48, ROUNDS=40 };
    uint64_t bar=BAR;
    memcpy(f.nv->pci.config+0x10,&bar,4);
    f.nv->pci.config[4]|=2; /* memory decoding */
    REQUIRE(!nvf_reset(&f));
    unsigned tail=0,head=0,phase=1,next=0;
    static unsigned char block[N][PG];
    static int page_of[1u<<16];
    watch=direct; held=seen=most=0;
    for (unsigned round=0;round<ROUNDS;round++) {
        int write_op=!(round&1);
        for (unsigned i=0;i<N;i++) {
            unsigned cid=1000+round*N+i;
            page_of[cid]=(int)i;
            if (write_op) {
                for (unsigned k=0;k<PG;k++) block[i][k]=(unsigned char)(round*7+i*13+k*3+(k>>8));
                memcpy(f.ram+DATA+i*PG,block[i],PG);
            } else memset(f.ram+DATA+i*PG,0xee,PG);
            put_io(tail,cid,write_op?1:2,(uint64_t)i*PG,PG,NVF_PA+DATA+i*PG);
            tail=(tail+1)%NVF_DEPTH;
            /* All with one doorbell, one each, or a few. */
            if (round%3==1 || (round%3==2 && i%5==4)) ring(2,tail);
        }
        ring(2,tail);
        unsigned done=0; uint64_t got=0;
        for (long spins=0;done<N;) {
            const uint32_t *e=(const uint32_t *)(f.ram+CQ+head*16);
            uint32_t last=__atomic_load_n(e+3,__ATOMIC_ACQUIRE);
            if (((last>>16)&1)!=phase) {
                REQUIRE(++spins<200000);
                usleep(20);
                continue;
            }
            unsigned cid=last&0xffff,i=(unsigned)page_of[cid];
            if (last>>17 || cid-1000u-round*N>=N || (got>>i&1) || (e[2]>>16)!=1) REQUIRE(!"a wrong completion");
            got|=1ull<<i;
            if (!write_op && memcmp(f.ram+DATA+i*PG,block[i],PG)) REQUIRE(!"completed before its data");
            done++; next++;
            if (++head==NVF_DEPTH) { head=0; phase^=1; }
            if (next%7==0) ring(3,head);
        }
        ring(3,head);
        checks++;
    }
    hv_nvme_quiesce(f.nv); /* the last one posts its completion, then its interrupt */
    pthread_mutex_lock(&f.nv->mu);
    REQUIRE(!f.nv->busy && !f.nv->cq[1].outstanding);
    pthread_mutex_unlock(&f.nv->mu);
    REQUIRE(f.disk.fd>=0 && pread(f.disk.fd,verify,N*PG,f.disk.offset)==N*PG && !memcmp(verify,block,N*PG));
    REQUIRE(!held);
    if (direct) REQUIRE(seen==N*ROUNDS && (threads ? most>1 : most==1));

    /* A small completion queue holds the commands back instead of losing any. */
    uint32_t kill_sq[16]={[0]=0,[10]=1},kill_cq[16]={[0]=4,[10]=1};
    f.tail[1]=0;
    REQUIRE(!nvf_submit(&f,0,kill_sq) && !nvf_submit(&f,0,kill_cq));
    memset(f.ram+SQ,0,2*PG);
    uint32_t create[16]={[0]=5,[6]=NVF_PA+CQ,[10]=1|(7u<<16),[11]=3};
    REQUIRE(!nvf_submit(&f,0,create));
    create[0]=1; create[6]=NVF_PA+SQ; create[10]=1|((NVF_DEPTH-1)<<16); create[11]=0x10001u;
    REQUIRE(!nvf_submit(&f,0,create));
    for (unsigned i=0;i<40;i++) put_io(i,1+i,2,(uint64_t)i*PG,PG,NVF_PA+DATA+i*PG);
    ring(2,40);
    head=0; phase=1;
    uint64_t got=0;
    for (unsigned done=0;done<40;done++) {
        const uint32_t *e=(const uint32_t *)(f.ram+CQ+head*16);
        uint32_t last=0;
        for (long spins=0;;spins++) {
            last=__atomic_load_n(e+3,__ATOMIC_ACQUIRE);
            if (((last>>16)&1)==phase) break;
            REQUIRE(spins<200000);
            usleep(20);
        }
        if (done==3) {
            usleep(20000); /* nobody takes the entries */
            pthread_mutex_lock(&f.nv->mu);
            REQUIRE(f.nv->cq[1].outstanding<=7);
            pthread_mutex_unlock(&f.nv->mu);
        }
        REQUIRE(!(last>>17) && (last&0xffff)>=1 && (last&0xffff)<=40 && !(got>>(last&0xffff)&1));
        got|=1ull<<(last&0xffff);
        if (++head==8) { head=0; phase^=1; }
        ring(3,head);
    }

    /* Turning the controller off waits for what runs and starts nothing more. */
    for (unsigned round=0;round<30;round++) {
        REQUIRE(!nvf_reset(&f));
        for (unsigned i=0;i<N;i++) put_io(i,1+i,round&1?1:2,(uint64_t)i*PG,PG,NVF_PA+DATA+i*PG);
        ring(2,N);
        if (round%3) usleep(round*40);
        nvf_reg(&f,0x14,0,4);
        REQUIRE(!f.nv->busy);
        memset(f.ram+DATA,0x3c,N*PG);
        memset(f.ram+CQ,0,PG);
        usleep(1000);
        for (unsigned k=0;k<N*PG;k++) if (f.ram[DATA+k]!=0x3c) REQUIRE(!"a transfer after the reset");
        for (unsigned k=0;k<PG;k++) if (f.ram[CQ+k]) REQUIRE(!"a completion after the reset");
    }
    /* And a stopped machine finishes what it has submitted. */
    REQUIRE(!nvf_reset(&f));
    for (unsigned i=0;i<N;i++) {
        memset(f.ram+DATA+i*PG,(int)(i+1),PG);
        put_io(i,1+i,1,(uint64_t)i*PG,PG,NVF_PA+DATA+i*PG);
    }
    ring(2,N);
    hv_nvme_quiesce(f.nv);
    REQUIRE(pread(f.disk.fd,verify,N*PG,f.disk.offset)==N*PG);
    for (unsigned i=0;i<N;i++) REQUIRE(verify[i*PG]==i+1 && verify[i*PG+PG-1]==i+1);
    watch=0;
    REQUIRE(!nvf_reset(&f));
}

int main(void) {
    for (unsigned run=0;run<4;run++) {
        int threads=run<2;
        direct=run&1;
        REQUIRE(!setenv("HV_NVME_DIRECT",direct?"1":"0",1));
        REQUIRE(!setenv("HV_NVME_THREADS",threads?"4":"0",1));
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
        deep(threads);
        code_dma();
        nvf_close(&f);
    }
    printf("NVMe buffered and direct queue checks passed (%u assertions)\n",checks);
    return 0;
}
