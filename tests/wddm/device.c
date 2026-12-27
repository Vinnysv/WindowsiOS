// SPDX-License-Identifier: GPL-2.0-or-later
/* In-memory PCI -> split queue -> control dispatcher -> renderer callbacks.
   The renderer is a recorder. This does not exercise Metal or real Windows. */
#include "gpu3d.h"
#include "virtio_gpu.h"
#include "gpu_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Atomic int checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"device:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
enum { RAM=65536, DESC=256, AVAIL=512, USED=768, BODY=1024, RESPONSE=4096, QSIZE=8 };
static const uint64_t aperture = 0x8000000000ull;
static _Alignas(4096) unsigned char mem[RAM], backing[4096];
static HvMachine vm;
static HvPcie bus;
static HvFbDisplay fb;
static HvVirtio *v;
static Hv3 *active;
static int irq, attempts, closed, reset_count, submit_count, unmapped, fail_init, fail_bind;
static uint32_t missing_cap;
static uint64_t ticket;
static uint16_t next;
static int notified;
static void wake_owner(HvMachine *m) { CHECK(m==&vm); ++notified; }
static pthread_mutex_t device_lock = PTHREAD_MUTEX_INITIALIZER;
static int device_locked;
void hv_dev_lock(HvMachine *m) { CHECK(m==&vm && !pthread_mutex_lock(&device_lock)); device_locked=1; }
void hv_dev_unlock(HvMachine *m) { CHECK(m==&vm && device_locked); device_locked=0; pthread_mutex_unlock(&device_lock); }

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t n) {
    CHECK(m == &vm);
    return pa <= RAM && n <= RAM-pa ? mem+pa : NULL;
}
HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) { return pa < RAM ? m->main_ram : NULL; }
void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t n) { CHECK(hv_phys_ptr(m,pa,n)); }
void hv_gicv3_set_irq(HvGic *g,int id,int level) { (void)g; (void)id; irq=level; }
void hv_gicv3_pend(HvGic *g,int id) { (void)g; (void)id; CHECK(0); }
void hv_gicv3_its_msi(HvGicIts *its,uint32_t dev,uint32_t ev) { (void)its;(void)dev;(void)ev;CHECK(0); }
H3_CMD(hv3_display_cmd) { (void)g;(void)cmd;(void)size;(void)out;*len=0;return H3_ERR; }
void hv3_cursor(Hv3 *g,const uint8_t *cmd,uint32_t size) { (void)g;(void)cmd;(void)size; }
void hv3_clear_scanout(Hv3 *g) { CHECK(active==g); }
void hv3_forget_view(Hv3 *g,uint32_t id) { CHECK(active==g && id); }
void hv3_display_close(Hv3 *g) { CHECK(active==g); }

static void caps(uint32_t id,uint32_t *ver,uint32_t *bytes) {
    *ver = id<=2 ? id : 0;
    *bytes = (id==missing_cap || (missing_cap==1 && id==2)) ? 0 :
        id==1 ? 308 : id==2 ? 1408 : id==4 ? 160 : id==7 ? 60 : 0;
}
static void fill(uint32_t id,uint32_t ver,void *data) {
    (void)ver; *(uint32_t*)data = id==1 || id==4 ? 1 : 2;
}
static int create_ctx(uint32_t id,uint32_t flags,uint32_t n,const char *s) {
    CHECK(id && flags && n && s && n<=64);
    return 0;
}
static void destroy_ctx(uint32_t id) { CHECK(id); }
static int submit(void *data,int id,int words) {
    CHECK(id==52 && words==1 && *(uint32_t*)data==0x12345678);
    submit_count++; return 0;
}
static int fence(uint32_t id,uint32_t flags,uint32_t ring,uint64_t cookie) {
    CHECK(id==52 && flags==0 && ring==7 && cookie); ticket=cookie; return 0;
}
static void poll_renderer(void) {}
static void runtime_reset(void) { CHECK(active); reset_count++; }
static int alloc_blob(const struct virgl_renderer_resource_create_blob_args *a) {
    CHECK(a->res_handle==16 && a->ctx_id==52 && a->size==4096); return 0;
}
static int map(uint32_t id,void **host,uint64_t *length) {
    CHECK(id==16);*host=backing;*length=sizeof backing;return 0;
}
static int unmap(uint32_t id) {
    uint32_t x;
    CHECK(id==16 && hv_gpu_xfer(&vm,aperture,&x,4,0)==-1);
    unmapped++;return 0;
}
static int map_info(uint32_t id,uint32_t *info) { CHECK(id==16); *info=VIRGL_RENDERER_MAP_CACHE_CACHED;return 0; }
int hv3_runtime_init(Hv3 *g) {
    attempts++;CHECK(!active && g->fences);
    if (fail_init) return -1;
    active=g;
    g->api=(Hv3API){.get_cap_set=caps,.fill_caps=fill,.context_create_with_flags=create_ctx,
        .context_destroy=destroy_ctx,.submit_cmd=submit,.context_create_fence=fence,
        .poll=poll_renderer,.reset=runtime_reset,.resource_create_blob=alloc_blob,
        .resource_map=map,.resource_unmap=unmap,.resource_get_map_info=map_info};
    return 0;
}
void hv3_runtime_close(Hv3 *g) { CHECK(active==g && g->fences); active=NULL;closed++; }
int hv3_egl_bind(Hv3 *g) { CHECK(active==g);return fail_bind ? -1 : 0; }
void hv3_egl_unbind(Hv3 *g) { CHECK(active==g); }

static uint32_t read_bar(unsigned off) {return (uint32_t)v->pci.bar_read(&v->pci,4,off,4);}
static void write_bar(unsigned off,unsigned value,unsigned bytes) {v->pci.bar_write(&v->pci,4,off,value,bytes);}
static void attach(void) {
    bus=(HvPcie){.m=&vm,.high_mmio_base=aperture,.high_mmio_size=2*H3_BAR_SIZE};
    v=hv_virtio_gpu_create(&vm,&bus,&fb);
    CHECK(v);
}
static void close_device(void) {
    hv_virtio_gpu_stop(v);hv_virtio_gpu_stop(v);
    CHECK(!active && !vm.gpu_window.aperture);
    free(v->dev);v=NULL;
}
static void negotiate(uint32_t features) {
    next=0;memset(mem,0,sizeof mem);
    write_bar(0x14,3,1);
    write_bar(8,1,4);write_bar(12,1,4);
    write_bar(8,0,4);write_bar(12,features,4);
    write_bar(0x14,11,1);
    write_bar(0x16,0,2);write_bar(0x18,QSIZE,2);
    write_bar(0x20,DESC,8);write_bar(0x28,AVAIL,8);write_bar(0x30,USED,8);
    write_bar(0x1c,1,2);write_bar(0x14,15,1);
    CHECK(v->driver_features==(HV_VIRTIO_F_VERSION_1|features));
}
static uint16_t word_at(unsigned offset) {uint16_t x;memcpy(&x,mem+offset,2);return x;}
static uint32_t data_at(unsigned offset) {uint32_t x;memcpy(&x,mem+offset,4);return x;}
static void enqueue(Hv3Header h,const uint32_t *body,unsigned n) {
    struct Desc {uint64_t addr;uint32_t bytes;uint16_t flags,next;} desc[]={
        {BODY,sizeof h,1,1},{BODY+sizeof h,n*4,1,2},{RESPONSE,2048,2,0}};
    if(!n)desc[0].next=2;
    CHECK(!irq && !v->q[0].out[0]);
    memcpy(mem+DESC,desc,sizeof desc);memcpy(mem+BODY,&h,sizeof h);
    if(n)memcpy(mem+BODY+sizeof h,body,n*4);
    memset(mem+RESPONSE,0xcc,2048);
    ++next;memcpy(mem+AVAIL+2,&next,2);
    write_bar(0x3000,0,2);
}
static void expect(uint32_t result,uint32_t length) {
    CHECK(irq && !v->q[0].out[0] && word_at(USED+2)==next);
    CHECK(data_at(USED+8+((next-1)%QSIZE)*8)==length);
    CHECK(data_at(RESPONSE)==result);
    CHECK(read_bar(0x1000)==1 && !irq);
}
static void check_mode(unsigned target,unsigned width,unsigned height) {
    enqueue((Hv3Header){.op=0x10a},(uint32_t[]){0,0},2);
    expect(0x1104,1056);
    CHECK(data_at(RESPONSE+24)==128);
    const unsigned char *e = mem+RESPONSE+32, *d = e+54;
    unsigned sum=0;
    for(int i=0;i<128;i++) sum+=e[i];
    CHECK(!(sum&255));
    unsigned w=d[2]+((d[4]>>4)<<8), h=d[5]+((d[7]>>4)<<8);
    unsigned total=(w+d[3]+((d[4]&15)<<8))*(h+d[6]+((d[7]&15)<<8));
    CHECK(w==width && h==height && total>0);
    CHECK(((d[0]+256*d[1])*10000u+total/2)/total==target);
    /* What viogpu3d lists, and the bytes behind the saved monitor's name.
       The driver replaces 54 to 125 and clears the image size at 21. */
    CHECK(!memcmp(e+46,"\xd1\xc0\xa9\xc0\x81\xc0\x8d\x40",8));
    sum=0;
    for(int i=0;i<54;i++) if(i!=21 && i!=22) sum+=e[i];
    CHECK((sum&255)==63);
}
static void check_edid(unsigned target) { check_mode(target,1280,960); }
static void swap_screen(unsigned w,unsigned h,unsigned hz) {
    unsigned prev=v->config_gen;
    hv_virtio_gpu_set_output(w,h);
    hv_virtio_gpu_poll(v);
    CHECK(irq && v->config_gen==(uint8_t)(prev+1));
    CHECK(read_bar(0x1000)==2 && !irq && read_bar(0x2000)==1);
    write_bar(0x2004,1,4);
    CHECK(!read_bar(0x2000));
    hv_virtio_gpu_poll(v);
    CHECK(!irq && v->config_gen==(uint8_t)(prev+1));
    if (!w) {w=1280;h=960;}
    check_mode(hz,w,h);
    enqueue((Hv3Header){.op=0x100},NULL,0);expect(0x1101,408);
    CHECK(data_at(RESPONSE+32)==w && data_at(RESPONSE+36)==h);
}
static void create_neptune(void) {
    uint32_t args[18]={4,7,0x74736574};
    enqueue((Hv3Header){.op=0x200,.ctx=52},args,18);
    expect(H3_OK,24);
}
static void deferred(void) {
    ticket=0;
    enqueue((Hv3Header){0x207,3,0xabcdef1212345678ull,52,7},(uint32_t[]){4,0,0x12345678},3);
    CHECK(ticket && !irq && v->q[0].out[0] && word_at(USED+2)==next-1);
}

int main(void) {
    vm.main_ram=&vm.ram[0];vm.nram=1;vm.ram[0]=(HvRam){.host=mem,.size=sizeof mem};
    CHECK(!pthread_mutex_init(&fb.mu,NULL));
    unsetenv("HV_WINDOWS_3D");
    setenv("HV_GPU_THREAD","0",1); /* device_thread.c has the other way */
    setenv("HV_WINDOWS_3D_HZ","120",1);
    attach();CHECK(!attempts && !hv_virtio_gpu_status(v) && bus.dev[0]==&v->pci);
    CHECK(read_bar(4)==2 && read_bar(0x200c)==0 && !v->pci.bar_size[2]);
    negotiate(2);
    check_edid(60);
    enqueue((Hv3Header){.op=0x100},NULL,0);expect(0x1101,408);
    enqueue((Hv3Header){.op=0x108},(uint32_t[]){0,0},2);expect(H3_ERR,24);
    write_bar(0x14,0,1); close_device();
    setenv("HV_WINDOWS_3D","1",1);
    for(int i=0;i<3;i++){
        fail_init=i==0;missing_cap=i==1?7:1;
        attach();CHECK(hv_virtio_gpu_status(v)==-1 && !active && !bus.dev[0] && !v->pci.bar_size[2]);
        close_device();
    }
    unsetenv("HV_WINDOWS_3D_HZ");
    missing_cap=4;attach();CHECK(hv_virtio_gpu_status(v)==1 && read_bar(0x200c)==3);
    negotiate(27);check_edid(60);close_device();
    setenv("HV_WINDOWS_3D_HZ","120",1);
    missing_cap=0;attach();
    CHECK(hv_virtio_gpu_status(v)==3 && bus.dev[0]==&v->pci);
    CHECK(read_bar(4)==27 && read_bar(0x200c)==4);
    CHECK(v->pci.bar_size[2]==H3_BAR_SIZE && v->pci.config[0x34]==0x90);
    CHECK(v->pci.config[0x90]==9 && v->pci.config[0x93]==8 && v->pci.config[0x95]==1);
    CHECK(v->pci.config[0x2e]==0 && v->pci.config[0x2f]==0x11);
    v->pci.config[4]=2;
    v->pci.config[0x1b]=(uint8_t)(aperture>>24);
    v->pci.config[0x1c]=(uint8_t)(aperture>>32);
    v->pci.on_decode_change(&v->pci);
    CHECK(hv_gpu_contains(&vm,aperture));
    negotiate(27);
    check_edid(120);
    swap_screen(1920,1080,60);
    swap_screen(2560,1440,60);
    swap_screen(3840,2160,60);
    CHECK(hv_virtio_gpu_mode_events()==3 && hv_virtio_gpu_mode_acks()==3);
    hv_virtio_gpu_retry_output();
    hv_virtio_gpu_retry_output();
    hv_virtio_gpu_poll(v);
    CHECK(irq && read_bar(0x1000)==2 && !irq);
    write_bar(0x2004,1,4);
    CHECK(hv_virtio_gpu_mode_events()==4 && hv_virtio_gpu_mode_acks()==4);
    hv_virtio_gpu_poll(v);
    CHECK(!irq);
    check_mode(60,3840,2160);
    swap_screen(0,0,120);
    hv_virtio_gpu_retry_output();
    hv_virtio_gpu_poll(v);
    CHECK(!irq);
    enqueue((Hv3Header){.op=0x100},NULL,0);expect(0x1101,408);
    enqueue((Hv3Header){.op=0x108},(uint32_t[]){3,0},2);expect(H3_INFO,40);
    CHECK(data_at(RESPONSE+24)==7 && data_at(RESPONSE+32)==60);
    enqueue((Hv3Header){.op=0x109},(uint32_t[]){7,0},2);expect(H3_CAP,84);
    CHECK(data_at(RESPONSE+24)==2);
    create_neptune();
    deferred();
    hv3_context_fence(active,52,7,ticket); hv_virtio_gpu_poll(v);expect(H3_OK,24);
    CHECK(data_at(RESPONSE+8)==0x12345678 && data_at(RESPONSE+12)==0xabcdef12 && data_at(RESPONSE+20)==7);
    enqueue((Hv3Header){.op=0x10c,.ctx=52},(uint32_t[]){16,2,1,0,3,0,4096,0},8);expect(H3_OK,24);
    enqueue((Hv3Header){.op=0x208},(uint32_t[]){16,0,0,0},4);expect(H3_MAP,32);
    uint32_t x=0x24681357;
    CHECK(hv_gpu_xfer(&vm,aperture,&x,sizeof x,1)==1 && !memcmp(backing,&x,sizeof x));
    deferred();uint64_t stale=ticket;
    write_bar(0x14,0,1);
    CHECK(!v->driver_features && !irq && reset_count==1 && unmapped==1 && !hv3_context(active,52));
    negotiate(27);create_neptune();deferred();
    hv3_context_fence(active,52,7,stale);hv_virtio_gpu_poll(v);CHECK(v->q[0].out[0] && !irq);
    hv3_context_fence(active,52,7,ticket);hv_virtio_gpu_poll(v);expect(H3_OK,24);
    uint64_t submits=0,errors=0;
    hv_virtio_gpu_stats(v,NULL,&submits,&errors);
    CHECK(submits==3 && submit_count==3 && !errors);
    // Proxy commands and their asynchronous completions do not acquire EGL.
    active->notify_ready=wake_owner;
    fail_bind=1;
    deferred();
    CHECK(hv3_async_only(active));
    hv3_context_fence(active,52,7,ticket);
    CHECK(notified==1 && !irq);
    hv_virtio_gpu_poll(v);expect(H3_OK,24);
    fail_bind=1;write_bar(0x14,0,1);
    CHECK(hv_virtio_gpu_status(v)==-1 && read_bar(4)==2 && !read_bar(0x200c));
    fail_bind=0;close_device();
    CHECK(attempts==5 && closed==4);
    pthread_mutex_destroy(&fb.mu);
    printf("WDDM device: %d checks (mock renderer), 2D fallback, PCI, capsets, blobs, fences and reset passed\n",(int)checks);
    return 0;
}
