// SPDX-License-Identifier: GPL-2.0-or-later
// Test-only Linux host. W and X are separate views of a private transient file.
#include "jit_region.h"
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
int hv_jit_region_open(HvJitRegion *r, size_t bytes) {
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
    if(hv_jit_region_attach(r,x,w,bytes))return -1;
    r->owned=1;
    return 0;
}
static void sys_icache_invalidate(void *p,size_t bytes){
    __builtin___clear_cache((char*)p,(char*)p+bytes);
}
#include "region-common.inc"
