// SPDX-License-Identifier: GPL-2.0-or-later
// The disk controller with several CPUs submitting at once, for the thread and
// address sanitizers. The machine around it is a stand-in: RAM, a device lock
// and an interrupt counter. tests/arm64/nvme_test.c runs the real one.
#include "nvme.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PG=4096, RAM=8<<20, CPUS=4, DEPTH=32, ROUNDS=60, BLOCKS=512, PA=0x40000000, BAR=0x20000000 };
int hv_knob[HV_K_COUNT];
static HvMachine m;
static HvRam ram;
static uint8_t *mem;
static unsigned raised[CPUS+1];
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"disk_queues.c:%d: %s\n",__LINE__,#x); abort(); } } while (0)

void hv_dev_lock(HvMachine *x) { pthread_mutex_lock(&x->dev_mu); }
void hv_dev_unlock(HvMachine *x) { pthread_mutex_unlock(&x->dev_mu); }
void hv_dma_written(HvMachine *x,uint64_t pa,uint64_t len) { (void)x; REQUIRE(pa>=PA && pa+len<=PA+RAM); }
int hv_machine_add_mmio(HvMachine *x,uint64_t pa,uint64_t size,void *opaque,
        uint64_t (*rd)(void *,uint64_t,unsigned),void (*wr)(void *,uint64_t,uint64_t,unsigned),const char *name) {
    x->mmio[x->nmmio++]=(HvMmio){pa,size,opaque,rd,wr,name,0};
    return 0;
}
static HvMmio *window(uint64_t pa) {
    for (int i=0;i<m.nmmio;i++) if (pa-m.mmio[i].pa<m.mmio[i].size) return &m.mmio[i];
    return NULL;
}
int hv_phys_read(HvMachine *x,uint64_t pa,void *buf,unsigned len) {
    (void)x;
    if (pa<PA || pa+len>PA+RAM) return -1;
    memcpy(buf,mem+(pa-PA),len);
    return 0;
}
int hv_phys_write(HvMachine *x,uint64_t pa,const void *buf,unsigned len) {
    (void)x;
    if (pa<PA || pa+len>PA+RAM) return -1;
    if (len==4) __atomic_store_n((uint32_t *)(mem+(pa-PA)),*(const uint32_t *)buf,__ATOMIC_RELEASE);
    else memcpy(mem+(pa-PA),buf,len);
    return 0;
}
void hv_gicv3_set_irq(HvGic *g,int line,int level) { (void)g; (void)line; (void)level; }
void hv_gicv3_pend(HvGic *g,int n) { (void)g; (void)n; }
void hv_gicv3_its_msi(HvGicIts *its,uint32_t dev,uint32_t event) {
    (void)its; (void)dev;
    REQUIRE(event<=CPUS);
    raised[event]++; /* under the device lock */
}

static HvDisk disk;
static HvPcie *bus;
static HvNvme *nv;
static void store(uint64_t reg,uint64_t v,unsigned size) {
    HvMmio *w=window(BAR+reg);
    REQUIRE(w && w->self_locked);
    w->write(w->opaque,BAR+reg-w->pa,v,size);
}
static uint8_t *at(unsigned off) { return mem+off; }

typedef struct { unsigned qid,tail,head,phase; } Queue;
static unsigned sq_at(unsigned q) { return (2*q+1)*PG; }
static unsigned cq_at(unsigned q) { return (2*q+2)*PG; }
static unsigned data_at(unsigned q) { return (32+DEPTH*4*q)*PG; }
static unsigned list_at(unsigned q,unsigned i) { return (900+q*DEPTH+i)*PG; }

static uint32_t take(Queue *q) {
    const uint32_t *e=(const uint32_t *)at(cq_at(q->qid)+q->head*16);
    for (long spins=0;;spins++) {
        uint32_t last=__atomic_load_n(e+3,__ATOMIC_ACQUIRE);
        if (((last>>16)&1)==q->phase) {
            if (++q->head==DEPTH) { q->head=0; q->phase^=1; }
            return last;
        }
        REQUIRE(spins<400000);
        if (spins>50) usleep(20);
    }
}
static void submit(Queue *q,const uint32_t cmd[16]) {
    memcpy(at(sq_at(q->qid)+q->tail*64),cmd,64);
    q->tail=(q->tail+1)%DEPTH;
}
static void admin(Queue *q,uint32_t op,uint32_t pa,uint32_t c10,uint32_t c11) {
    uint32_t cmd[16]={[0]=op|(7u<<16),[1]=1,[6]=pa,[10]=c10,[11]=c11};
    submit(q,cmd);
    store(0x1000,q->tail,4);
    REQUIRE(!(take(q)>>17));
    store(0x1004,q->head,4);
}
static void start(Queue *q) {
    store(0x14,0,4);
    memset(mem+PG,0,2*(CPUS+1)*PG);
    *q=(Queue){0,0,0,1};
    store(0x24,(DEPTH-1)*0x10001u,4);
    store(0x28,PA+sq_at(0),8);
    store(0x30,PA+cq_at(0),8);
    store(0x14,0x460001,4);
    for (unsigned c=1;c<=CPUS;c++) {
        admin(q,5,PA+cq_at(c),c|((DEPTH-1)<<16),3|(c<<16));
        admin(q,1,PA+sq_at(c),c|((DEPTH-1)<<16),1|(c<<16));
    }
}

/* Each CPU has a queue and its own part of the disk. */
static void *cpu(void *arg) {
    Queue q={(unsigned)(uintptr_t)arg,0,0,1};
    unsigned seed=q.qid*7919;
    uint8_t version[BLOCKS]={0};
    for (unsigned round=0;round<ROUNDS;round++) {
        unsigned n=1+rand_r(&seed)%(DEPTH-1),first=rand_r(&seed)%(BLOCKS-4*DEPTH),block[DEPTH],pages[DEPTH];
        int wr=round&1?0:1;
        for (unsigned i=0;i<n;i++) {
            pages[i]=1+rand_r(&seed)%4;
            block[i]=first+4*i;
            unsigned d=data_at(q.qid-1)+i*4*PG;
            for (unsigned p=0;p<pages[i];p++) {
                unsigned b=block[i]+p;
                if (wr) version[b]=(uint8_t)(1+rand_r(&seed)%255);
                memset(at(d+p*PG),wr?version[b]:0xee,PG);
                uint64_t pa=PA+d+p*PG;
                if (p) memcpy(at(list_at(q.qid-1,i)+(p-1)*8),&pa,8);
            }
            uint64_t p2=pages[i]==2?PA+d+PG:PA+list_at(q.qid-1,i),lba=((uint64_t)(q.qid-1)*BLOCKS+block[i])*8;
            uint32_t cmd[16]={[0]=(wr?1u:2u)|(i<<16),[1]=1,[6]=PA+d,[8]=(uint32_t)p2,[10]=(uint32_t)lba,[12]=pages[i]*8-1};
            submit(&q,cmd);
            if (rand_r(&seed)%3==0) store(0x1000+8*q.qid,q.tail,4);
        }
        store(0x1000+8*q.qid,q.tail,4);
        uint32_t got=0;
        for (unsigned i=0;i<n;i++) {
            uint32_t e=take(&q),cid=e&0xffff;
            REQUIRE(!(e>>17) && cid<n && !(got>>cid&1));
            got|=1u<<cid;
            for (unsigned p=0;!wr && p<pages[cid];p++) {
                const uint8_t *s=at(data_at(q.qid-1)+(cid*4+p)*PG);
                REQUIRE(s[0]==version[block[cid]+p] && s[PG-1]==s[0]);
            }
            if (rand_r(&seed)%4==0) store(0x1004+8*q.qid,q.head,4);
        }
        store(0x1004+8*q.qid,q.head,4);
        if (round%8==0) {
            uint32_t flush[16]={[1]=1};
            submit(&q,flush);
            store(0x1000+8*q.qid,q.tail,4);
            REQUIRE(!(take(&q)>>17));
            store(0x1004+8*q.qid,q.head,4);
        }
    }
    return NULL;
}

int main(void) {
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra,PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m.dev_mu,&ra);
    mem=aligned_alloc(16384,RAM);
    memset(mem,0,RAM);
    ram=(HvRam){.pa=PA,.size=RAM,.host=mem};
    m.ram[0]=ram; m.nram=1; m.main_ram=&m.ram[0];
    char name[]="/tmp/windowsios-disk-XXXXXX";
    disk.fd=mkstemp(name);
    REQUIRE(disk.fd>=0 && !unlink(name));
    disk.size=(uint64_t)CPUS*BLOCKS*PG;
    REQUIRE(!ftruncate(disk.fd,(off_t)disk.size));
    for (int threads=0;threads<=4;threads+=2) {
        char n[2]={(char)('0'+threads),0};
        setenv("HV_NVME_THREADS",n,1);
        m.nmmio=0;
        memset(raised,0,sizeof raised);
        bus=hv_pcie_create(&m,NULL,0x10000000,1u<<20,BAR,1u<<20,64);
        hv_pcie_set_its(bus,(HvGicIts *)&m,0xdead0000);
        nv=hv_nvme_create(&m,bus,&disk,"TEST");
        REQUIRE(nv && nv->workers==threads);
        uint32_t bar=BAR;
        memcpy(nv->pci.config+0x10,&bar,4);
        nv->pci.config[4]|=2;
        nv->pci.config[nv->pci.msix_cap+3]|=0x80;
        for (unsigned v=0;v<=CPUS;v++) nv->pci.msix_table[v]=(HvPciMsixEntry){.addr_lo=0xdead0000,.data=v};
        Queue q;
        for (int again=0;again<2;again++) {
            start(&q);
            /* The disk's old content is not what the CPUs expect. */
            REQUIRE(!ftruncate(disk.fd,0) && !ftruncate(disk.fd,(off_t)disk.size));
            pthread_t t[CPUS];
            for (uintptr_t c=0;c<CPUS;c++) REQUIRE(!pthread_create(&t[c],NULL,cpu,(void *)(c+1)));
            for (unsigned c=0;c<CPUS;c++) pthread_join(t[c],NULL);
            for (unsigned c=0;c<=CPUS;c++) REQUIRE(raised[c]);
        }
        hv_nvme_stop(nv);
        REQUIRE(!nv->busy && !nv->workers);
        free(nv);
        free(bus);
    }
    puts("disk queues passed: 4 CPUs with 0, 2 and 4 workers");
    return 0;
}
