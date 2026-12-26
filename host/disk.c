#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "../core/machine.h"
#include "disk.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly) {
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) return -1;
    struct stat st;
    if (fstat(d->fd, &st) != 0 || (uint64_t)st.st_size < offset) {
        close(d->fd);
        return -1;
    }
    d->offset = offset;
    d->size = (uint64_t)st.st_size - offset;
    d->readonly = readonly;
    return 0;
}

void hv_disk_close(HvDisk *d) {
    if (d->fd >= 0) close(d->fd);
    d->fd = -1;
}

/* One normal 1 MiB command can contain 256 nonadjacent 4 KiB pages.
   Use the caller's array directly. A short transfer within an element
   completes that element with a positional scalar call, leaving the
   descriptor list intact for the caller's DMA invalidation. */
int hv_disk_iov(HvDisk *d, uint64_t off, const struct iovec *iov, int count, int write_op, uint64_t *done) {
    if (!done) return -1;
    *done = 0;
    if (!d || d->fd < 0 || (write_op && d->readonly) || count < 0 || (count && !iov) ||
        off > d->size || d->offset > INT64_MAX || off > INT64_MAX - d->offset) return -1;
    uint64_t pos = d->offset + off;
    uint64_t room = d->size - off;
    if (room > INT64_MAX - pos) room = INT64_MAX - pos;
    uint64_t left = 0;
    for (int i = 0; i < count; i++) {
        size_t len = iov[i].iov_len;
        if (len > room - left || (len && !iov[i].iov_base) ||
            len > UINTPTR_MAX - (uintptr_t)iov[i].iov_base) return -1;
        left += len;
    }
    enum { MAX_BYTES = 1u << 30, MAX_VECS = 256 };
    size_t skip = 0;
    while (left) {
        while (count && !iov->iov_len) { iov++; count--; }
        int batch = count < MAX_VECS ? count : MAX_VECS;
#ifdef IOV_MAX
        if (batch > IOV_MAX) batch = IOV_MAX;
#endif
        /* Keep the byte count representable even on hosts with a smaller
           limit than SSIZE_MAX. The ordinary NVMe path never needs this. */
        if (skip || left > MAX_BYTES) batch = 1;
        ssize_t n;
        do {
#if defined(__APPLE__) || defined(__linux__)
            if (batch > 1) {
                n = write_op ? pwritev(d->fd, iov, batch, (off_t)pos)
                             : preadv(d->fd, iov, batch, (off_t)pos);
            } else
#endif
            {
                uint8_t *p = (uint8_t *)iov->iov_base + skip;
                size_t len = iov->iov_len - skip;
                if (len > MAX_BYTES) len = MAX_BYTES;
                n = write_op ? pwrite(d->fd, p, len, (off_t)pos)
                             : pread(d->fd, p, len, (off_t)pos);
            }
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return -1;
        *done += (uint64_t)n;
        if ((uint64_t)n == left) break;
        pos += (uint64_t)n;
        left -= (uint64_t)n;
        skip += (size_t)n;
        while (count && skip >= iov->iov_len) {
            skip -= iov->iov_len;
            iov++;
            count--;
        }
    }
    return 0;
}

int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    if (len > SIZE_MAX) return -1;
    struct iovec v = {buf, (size_t)len};
    uint64_t done;
    return hv_disk_iov(d, off, &v, 1, 0, &done);
}

int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    if (len > SIZE_MAX) return -1;
    struct iovec v = {(void *)buf, (size_t)len};
    uint64_t done;
    return hv_disk_iov(d, off, &v, 1, 1, &done);
}

/* HV_FLUSH: 0 fsync; 1 nothing here, what was written is safe in the host's cache as long as the
   host runs; 2 fcntl(F_BARRIERFSYNC). */
int hv_disk_flush(HvDisk *d) {
    if (d->readonly) return 0;
    switch (hv_knob[HV_K_FLUSH]) {
    case 1: return 0;
#ifdef F_BARRIERFSYNC
    case 2: return fcntl(d->fd, F_BARRIERFSYNC) == -1 ? -1 : 0;
#endif
    default: return fsync(d->fd);
    }
}

int hv_disk_sync(HvDisk *d) {
    if (d->fd < 0 || d->readonly) return 0;
    return fsync(d->fd);
}
