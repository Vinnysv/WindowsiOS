// SPDX-License-Identifier: GPL-2.0-or-later
// One range per file, whoever maps it, and none left behind.
#include "../../scripts/dxmt_shared_map.inc"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

static int file(size_t size) {
    char name[] = "/tmp/shared-map-XXXXXX";
    int fd = mkstemp(name);
    assert(fd >= 0 && !unlink(name) && !ftruncate(fd, (off_t)size));
    return fd;
}

static void expect(uint64_t ranges, uint64_t bytes, uint64_t saved) {
    uint64_t s[4];
    dxmt_shared_stats(s);
    assert(s[0] == ranges && s[1] == bytes && s[2] == saved);
}

static void basics() {
    const size_t page = (size_t)getpagesize(), size = 8 * page;
    int a = file(size), b = file(size), again = dup(a);
    char *p = (char *)dxmt_shared_map(a, 0, size);
    char *q = (char *)dxmt_shared_map(again, 0, size - 100); // another descriptor, unaligned size
    char *other = (char *)dxmt_shared_map(b, 0, size);
    assert(p != MAP_FAILED && p == q && other != MAP_FAILED && other != p);
    char *tail = (char *)dxmt_shared_map(a, 2 * page, 6 * page); // another window
    assert(tail != MAP_FAILED && tail != p);
    expect(3, 22 * page, size);
    close(a);
    close(again);
    dxmt_shared_unmap(p, size);
    strcpy(q + 2 * page, "still mapped"); // its other user remains
    assert(!strcmp(tail, "still mapped"));
    dxmt_shared_unmap(q, size - 100);
    dxmt_shared_unmap(tail, 6 * page);
    dxmt_shared_unmap(other, size);
    expect(0, 0, 0);

    // A request beyond the first user's range gets its own.
    char *small = (char *)dxmt_shared_map(b, 0, page), *large = (char *)dxmt_shared_map(b, 0, size);
    assert(small != large);
    dxmt_shared_unmap(small, page);
    large[size - 1] = 1;
    dxmt_shared_unmap(large, size);
    close(b);
    expect(0, 0, 0);

    // A mapping the table never saw is just unmapped.
    void *plain = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    dxmt_shared_unmap(plain, page);
    assert(dxmt_shared_map(-1, 0, page) == MAP_FAILED && dxmt_shared_map(0, 1, page) == MAP_FAILED &&
           dxmt_shared_map(0, 0, 0) == MAP_FAILED && dxmt_shared_map(0, 0, SIZE_MAX) == MAP_FAILED);
    dxmt_shared_unmap(NULL, page);
    dxmt_shared_unmap(MAP_FAILED, page);
    void *heap = dxmt_host_alloc(4096);
    assert(heap && !dxmt_alloc_wait(1000));
    free(heap);
}

// Producers, consumers and the scanout come and go on their own threads.
static void churn() {
    enum { FILES = 24, THREADS = 8, ROUNDS = 4000 };
    const size_t size = 4 * (size_t)getpagesize();
    int fds[FILES];
    for (int i = 0; i < FILES; i++) {
        fds[i] = file(size);
        assert(pwrite(fds[i], &i, sizeof i, 0) == sizeof i);
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; t++)
        threads.emplace_back([&, t] {
            unsigned seed = 7919u * (unsigned)(t + 1);
            void *held[FILES] = {};
            for (int r = 0; r < ROUNDS; r++) {
                int i = (int)((seed = seed * 1103515245u + 12345u) >> 16) % FILES;
                if (held[i]) {
                    dxmt_shared_unmap(held[i], size);
                    held[i] = NULL;
                } else {
                    held[i] = dxmt_shared_map(fds[i], 0, size);
                    assert(held[i] != MAP_FAILED);
                }
                for (int j = 0; j < FILES; j++) assert(!held[j] || *(int *)held[j] == j);
            }
            for (void *p : held)
                if (p) dxmt_shared_unmap(p, size);
        });
    for (auto &t : threads) t.join();
    expect(0, 0, 0);
    for (int fd : fds) close(fd);
}

int main() {
    basics();
    churn();
    puts("shared files: one range each, released with the last user");
}
