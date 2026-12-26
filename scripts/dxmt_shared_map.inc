/* Windows iOS modification: one address range per shared file.
 *
 * An iPhone app has only a few GiB of address space left beside the guest's
 * RAM and the translator. Every Windows process runs its renderer in this one
 * process, so a window surface would otherwise be mapped by its producer, by
 * each consumer, by both resource tables and by the scanout. All of them get
 * the same range here. It goes away with its last user. */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct dxmt_shared_range {
  dev_t dev;
  ino_t ino;
  uint64_t offset;
  size_t length;
  void *base;
  uint64_t refs;
  struct dxmt_shared_range *next_file, *next_base;
};

enum { DXMT_SHARED_BUCKETS = 512 };
static pthread_mutex_t dxmt_shared_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dxmt_shared_range *dxmt_shared_files[DXMT_SHARED_BUCKETS];
static struct dxmt_shared_range *dxmt_shared_bases[DXMT_SHARED_BUCKETS];
/* ranges, mapped bytes, bytes not mapped again, allocations that had to wait */
static uint64_t dxmt_shared_count[4];

static size_t
dxmt_shared_bucket(uint64_t key) {
  return (size_t)((key * 0x9e3779b97f4a7c15ull) >> 55);
}

/* offset must be page aligned. Returns MAP_FAILED with errno set. */
extern "C" void *
dxmt_shared_map(int fd, uint64_t offset, size_t size) {
  const size_t page = (size_t)getpagesize();
  struct stat st;
  if (!size || (offset & (page - 1)) || size > SIZE_MAX - (page - 1)) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  if (fstat(fd, &st) != 0)
    return MAP_FAILED;
  const size_t length = (size + page - 1) & ~(page - 1);
  if (!S_ISREG(st.st_mode) || !st.st_ino)
    return mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)offset);

  const size_t slot = dxmt_shared_bucket((uint64_t)st.st_ino);
  pthread_mutex_lock(&dxmt_shared_lock);
  /* The mapping keeps the unlinked file alive, so its inode number cannot
   * name another file while the range is listed. */
  for (struct dxmt_shared_range *r = dxmt_shared_files[slot]; r; r = r->next_file) {
    if (r->ino != st.st_ino || r->dev != st.st_dev || r->offset != offset || r->length < length)
      continue;
    r->refs++;
    dxmt_shared_count[2] += r->length;
    pthread_mutex_unlock(&dxmt_shared_lock);
    return r->base;
  }
  void *base = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)offset);
  if (base != MAP_FAILED) {
    struct dxmt_shared_range *r = (struct dxmt_shared_range *)calloc(1, sizeof(*r));
    if (r) { /* an unlisted range is simply unmapped by its only user */
      const size_t home = dxmt_shared_bucket((uint64_t)(uintptr_t)base);
      r->dev = st.st_dev;
      r->ino = st.st_ino;
      r->offset = offset;
      r->length = length;
      r->base = base;
      r->refs = 1;
      r->next_file = dxmt_shared_files[slot];
      dxmt_shared_files[slot] = r;
      r->next_base = dxmt_shared_bases[home];
      dxmt_shared_bases[home] = r;
      dxmt_shared_count[0]++;
      dxmt_shared_count[1] += length;
    }
  }
  pthread_mutex_unlock(&dxmt_shared_lock);
  return base;
}

extern "C" void
dxmt_shared_unmap(void *base, size_t size) {
  if (!base || base == MAP_FAILED)
    return;
  pthread_mutex_lock(&dxmt_shared_lock);
  struct dxmt_shared_range **at = &dxmt_shared_bases[dxmt_shared_bucket((uint64_t)(uintptr_t)base)];
  while (*at && (*at)->base != base)
    at = &(*at)->next_base;
  struct dxmt_shared_range *r = *at;
  if (!r) {
    munmap(base, size);
  } else if (--r->refs) {
    dxmt_shared_count[2] -= r->length;
  } else {
    *at = r->next_base;
    at = &dxmt_shared_files[dxmt_shared_bucket((uint64_t)r->ino)];
    while (*at != r)
      at = &(*at)->next_file;
    *at = r->next_file;
    dxmt_shared_count[0]--;
    dxmt_shared_count[1] -= r->length;
    munmap(base, r->length);
    free(r);
  }
  pthread_mutex_unlock(&dxmt_shared_lock);
}

extern "C" void
dxmt_shared_stats(uint64_t out[4]) {
  pthread_mutex_lock(&dxmt_shared_lock);
  for (int i = 0; i < 4; i++)
    out[i] = dxmt_shared_count[i];
  pthread_mutex_unlock(&dxmt_shared_lock);
}

/* An allocation failed. Other clients release memory all the time, so wait a
 * little and let the caller try again. Zero once it should give up. */
extern "C" int
dxmt_alloc_wait(unsigned attempt) {
  if (!attempt) {
    pthread_mutex_lock(&dxmt_shared_lock);
    dxmt_shared_count[3]++;
    pthread_mutex_unlock(&dxmt_shared_lock);
  }
  if (attempt >= 1000)
    return 0;
  const struct timespec pause = {0, 2000000};
  nanosleep(&pause, NULL);
  return 1;
}

extern "C" void *
dxmt_host_alloc(size_t size) {
  void *p;
  for (unsigned attempt = 0; !(p = malloc(size)) && dxmt_alloc_wait(attempt); attempt++) {
  }
  return p;
}
