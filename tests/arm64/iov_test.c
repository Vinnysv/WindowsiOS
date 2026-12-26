// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise the production disk object with --wrap on the four positional
   calls. Short successful transfers reach a real unlinked temporary file. */
#include "disk.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "iov line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

ssize_t __real_pread(int, void *, size_t, off_t);
ssize_t __real_pwrite(int, const void *, size_t, off_t);
ssize_t __real_preadv(int, const struct iovec *, int, off_t);
ssize_t __real_pwritev(int, const struct iovec *, int, off_t);

enum { HEAD = 137, OFFSET = 51, N = 519, STRIDE = 32, SIZE = N*STRIDE };
static HvDisk disk;
static unsigned char file[SIZE], expected[SIZE], data[SIZE], reference[SIZE];
static struct iovec vec[N], saved[N];
static unsigned cases, interruptions, short_ops, scalar_ops, vector_ops;
static struct {
    int write, interrupt, err;
    unsigned calls;
    size_t limit, progress, chunk;
} fault;

static ssize_t transfer(int fd, const struct iovec *v, int count, off_t off, int write, int vector) {
    CHECK(fd == disk.fd && write == fault.write);
    CHECK(off == (off_t)(HEAD + OFFSET + fault.progress));
    CHECK(count > 0 && count <= 256 && ++fault.calls < 4096);
    if (fault.interrupt && fault.calls % 3 == 1) {
        interruptions++;
        errno = EINTR;
        return -1;
    }
    if (fault.progress == fault.limit) {
        if (!fault.err) return 0;
        errno = fault.err;
        return -1;
    }
    size_t left = fault.limit - fault.progress;
    if (left > fault.chunk) left = fault.chunk;
    struct iovec part[256];
    int n = 0;
    for (; n < count && left; n++) {
        part[n] = v[n];
        if (part[n].iov_len > left) part[n].iov_len = left;
        left -= part[n].iov_len;
    }
    if (n < count || part[n-1].iov_len < v[n-1].iov_len) short_ops++;
    ssize_t ret;
    if (vector) {
        vector_ops++;
        ret = write ? __real_pwritev(fd, part, n, off) : __real_preadv(fd, part, n, off);
    } else {
        scalar_ops++;
        ret = write ? __real_pwrite(fd, part[0].iov_base, part[0].iov_len, off)
                    : __real_pread(fd, part[0].iov_base, part[0].iov_len, off);
    }
    if (ret > 0) fault.progress += (size_t)ret;
    return ret;
}

ssize_t __wrap_pread(int fd, void *p, size_t len, off_t off) {
    struct iovec v = {p,len};
    return transfer(fd,&v,1,off,0,0);
}
ssize_t __wrap_pwrite(int fd, const void *p, size_t len, off_t off) {
    struct iovec v = {(void *)p,len};
    return transfer(fd,&v,1,off,1,0);
}
ssize_t __wrap_preadv(int fd, const struct iovec *v, int count, off_t off) {
    return transfer(fd,v,count,off,0,1);
}
ssize_t __wrap_pwritev(int fd, const struct iovec *v, int count, off_t off) {
    return transfer(fd,v,count,off,1,1);
}

static void trial(int write, int n, size_t chunk, size_t limit, int err) {
    cases++;
    for (unsigned i = 0; i < SIZE; ++i) {
        data[i] = (i * 31 + 23 + i / STRIDE) & 255;
        file[i] = (i * 17 + 5 + i / 33) & 255;
    }
    memcpy(reference,data,SIZE);
    memcpy(expected,file,SIZE);
    CHECK(__real_pwrite(disk.fd,file,SIZE,0) == SIZE);
    size_t length = 0;
    for (int i = 0; i < n; i++) {
        /* Nonadjacent, unaligned spans, including empty leading/interior
           and trailing segments across more than two syscall batches. */
        size_t at = ((i * 101) % N) * STRIDE + 1;
        size_t len = n > 1 && (i % 7 == 0 || i == n - 1) ? 0 : (i * 11 + 13) % 29 + 1;
        vec[i] = (struct iovec){len ? data + at : NULL,len};
        for (size_t j = 0; j < len; ++j, ++length) {
            if (length >= limit) continue;
            size_t pos = HEAD + OFFSET + length;
            if (write) expected[pos] = data[at+j];
            else reference[at+j] = file[pos];
        }
    }
    memcpy(saved,vec,sizeof vec);
    fault = (__typeof__(fault)){.write=write,.interrupt=chunk<SIZE,.err=err,.limit=limit,.chunk=chunk};
    uint64_t done = UINT64_MAX;
    int result = hv_disk_iov(&disk,OFFSET,vec,n,write,&done);
    CHECK(result == (limit < length ? -1 : 0));
    CHECK(done == (limit < length ? limit : length) && done == fault.progress);
    CHECK(!memcmp(saved,vec,sizeof vec));
    CHECK(__real_pread(disk.fd,file,SIZE,0) == SIZE);
    CHECK(!memcmp(expected,file,SIZE) && !memcmp(reference,data,SIZE));
    CHECK(lseek(disk.fd,0,SEEK_CUR) == 0);
}

static void validation(void) {
    struct iovec v[] = {{data,8},{data+8,8}};
    uint64_t done;
    fault.calls = 0;
#define BAD(off,buf,count,wr) do { \
        done = 123; \
        CHECK(hv_disk_iov(&disk,off,buf,count,wr,&done) == -1 && !done && !fault.calls); \
        cases++; \
    } while (0)
    BAD(disk.size-15,v,2,1);
    BAD(disk.size-15,v,2,0);
    BAD(UINT64_MAX,v,1,0);
    BAD(0,NULL,1,0);
    BAD(0,v,-1,1);
    disk.readonly = 1;
    BAD(0,v,2,1);
    disk.readonly = 0;
    v[1].iov_base = NULL;
    BAD(0,v,2,1);
    v[1].iov_base = data;
    v[1].iov_len = SIZE_MAX;
    BAD(0,v,2,0);
    disk.offset = INT64_MAX-4;
    BAD(0,v,1,1);
    disk.offset = UINT64_MAX;
    BAD(1,v,1,0);
    disk.offset = HEAD;
    CHECK(!hv_disk_iov(&disk,disk.size,NULL,0,0,&done) && !done && !fault.calls);
    CHECK(hv_disk_iov(&disk,0,v,1,0,NULL) == -1 && !fault.calls);
}

int main(void) {
    char name[] = "/tmp/winios-iov-XXXXXX";
    disk.fd = mkstemp(name);
    CHECK(disk.fd >= 0 && !unlink(name));
    disk.offset = HEAD;
    disk.size = SIZE - HEAD - 7;
    validation();
    for (int write = 0; write <= 1; ++write) {
        trial(write,1,3,SIZE,0);
        trial(write,1,3,7,EIO);
        trial(write,N,SIZE,SIZE,0);
        trial(write,N,37,SIZE,0);
        trial(write,N,97,5273,write ? ENOSPC : EIO);
        for (unsigned cut = 0; cut <= 80; ++cut) {
            trial(write,12,19,cut,EIO);
            trial(write,12,23,cut,0);
        }
    }
    hv_disk_close(&disk);
    CHECK(disk.fd == -1 && interruptions && short_ops && scalar_ops && vector_ops);
    printf("disk vectors %u cases, %u interrupted and %u short calls passed\n",
           cases,interruptions,short_ops);
    return 0;
}
