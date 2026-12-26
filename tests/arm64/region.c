// SPDX-License-Identifier: GPL-2.0-or-later
// Test-only Linux host. W and X are separate views of a private transient file.
#include "jit_region.h"
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
int hv_jit_region_open(HvJitRegion *r, size_t bytes) {
#ifdef HV_TEST_QEMU
    // qemu-user tracks translated guest text by virtual page. A write through
    // an alias will not invalidate its own translation of the other address.
    void *x=mmap(NULL,bytes,PROT_READ|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(x==MAP_FAILED)return -1;
    void *w=x;
#else
    int fd=memfd_create("core-test",MFD_CLOEXEC);
    if(fd<0)return -1;
    if(ftruncate(fd,bytes)) {close(fd);return -1;}
    void *w=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    void *x=mmap(NULL,bytes,PROT_READ|PROT_EXEC,MAP_SHARED,fd,0);
    close(fd);
    if(w==MAP_FAILED || x==MAP_FAILED) {
        if(w!=MAP_FAILED)munmap(w,bytes);
        if(x!=MAP_FAILED)munmap(x,bytes);
        return -1;
    }
#endif
    // The upstream cache exhaustion test asks for a 1 KiB logical region.
    // Linux maps whole pages. Keep the requested capacity, as the Mac does.
    if(hv_jit_region_attach(r,x,w,bytes < 4096 ? 4096 : bytes))return -1;
    r->capacity=bytes/sizeof(uint32_t);
    r->owned=1;
    return 0;
}
static void sys_icache_invalidate(void *p,size_t bytes){
    __builtin___clear_cache((char*)p,(char*)p+bytes);
}
#ifdef HV_TEST_QEMU
#define hv_jit_write raw_write
#endif
#include "region-common.inc"
#ifdef HV_TEST_QEMU
#undef hv_jit_write
#include <stdlib.h>
void hv_jit_write(HvJitRegion *r,uint32_t *start,const void *src,size_t size) {
    if(mprotect(r->base,r->capacity*4,PROT_READ|PROT_WRITE))abort();
    raw_write(r,start,src,size);
    if(mprotect(r->base,r->capacity*4,PROT_READ|PROT_EXEC))abort();
}
#endif
