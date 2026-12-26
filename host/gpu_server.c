// SPDX-License-Identifier: GPL-2.0-or-later
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "gpu_link.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(GLRequest) == 32 && sizeof(GLReply) == 48, "GPU wire format");

/* Only the VM's private Unix socket is exposed here. The worker owns the
   accepted fd and all session resources. Lifecycle calls interrupt the fd
   with shutdown, leaving close to that worker to avoid descriptor reuse. */
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    pthread_t thread;
    int server, wake[2], client, active, stopping;
    uint64_t generation;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
} service = {.server = -1, .client = -1};

static uint64_t monotonic_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int configure(int fd) {
    int bits = fcntl(fd, F_GETFL);
    if (bits < 0 || fcntl(fd, F_SETFL, bits | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) return -1;
#endif
    return 0;
}

/* Bound the entire transfer, even if the peer keeps sending single bytes.
   Attempt the common small read/write without an extra poll syscall. */
static int transfer(int fd, void *p, size_t len, int writing, unsigned seconds) {
    uint8_t *bytes = p;
    uint64_t deadline = monotonic_ns() + (uint64_t)seconds * 1000000000u;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (len) {
        uint64_t now = monotonic_ns();
        if (now >= deadline) return -1;
        ssize_t n = writing ? send(fd, bytes, len, flags) : recv(fd, bytes, len, 0);
        if (n > 0) {
            bytes += n;
            len -= (size_t)n;
            continue;
        }
        if (n == 0) return -1;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        struct pollfd wait = {.fd = fd, .events = writing ? POLLOUT : POLLIN};
        int rc = poll(&wait, 1, (int)((deadline - now + 999999) / 1000000));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(wait.revents & wait.events)) return -1;
    }
    return 0;
}

static int current(uint64_t generation) {
    pthread_mutex_lock(&lock);
    int live = service.active && !service.stopping && generation == service.generation;
    pthread_mutex_unlock(&lock);
    return live;
}

static void serve(int fd, uint64_t generation) {
    void *session = NULL;
    uint8_t *in = NULL, *out = NULL;
    uint32_t sequence = 1;
    while (sequence && current(generation)) {
        GLRequest req;
        if (transfer(fd, &req, sizeof req, 0, session ? 15 : 5)) break;
        GLReply reply = {.magic = GLINK_MAGIC, .version = GLINK_VERSION, .sequence = req.sequence};
        if (req.magic != GLINK_MAGIC || req.version != GLINK_VERSION ||
            req.sequence != sequence || req.bytes > GLINK_LIMIT ||
            (!session && (req.op != GL_HELLO || req.bytes || req.flags || req.count || req.slot))) {
            reply.status = GL_INVALID;
        } else {
            if (req.bytes && transfer(fd, in, req.bytes, 0, 15)) break;
            if (!current(generation)) break;
            uint64_t begin = monotonic_ns();
            if (!session) {
                in = malloc(GLINK_LIMIT);
                out = calloc(1, GLINK_LIMIT);
                if (in && out) session = glink_open();
                if (!session) reply.status = GL_RESOURCE;
            }
            if (session) glink_handle(session, &req, in, &reply, out);
            reply.host_ns = monotonic_ns() - begin;
            if (reply.bytes > GLINK_LIMIT) reply.status = GL_FAILED;
        }
        if (reply.status != GL_OK) {
            reply.bytes = 0;
            reply.completed = 0;
        }
        if (!current(generation) || transfer(fd, &reply, sizeof reply, 1, 5) ||
            reply.status != GL_OK || (reply.bytes && transfer(fd, out, reply.bytes, 1, 15))) break;
        ++sequence;
    }
    if (session) glink_close(session);
    free(out);
    free(in);
}

static void *worker(void *unused) {
    (void)unused;
    struct pollfd waits[] = {{.fd = service.server, .events = POLLIN},
                             {.fd = service.wake[0], .events = POLLIN}};
    for (;;) {
        if (poll(waits, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (waits[1].revents || !(waits[0].revents & POLLIN)) break;
        pthread_mutex_lock(&lock);
        if (service.stopping) {
            pthread_mutex_unlock(&lock);
            break;
        }
        int fd = accept(service.server, NULL, NULL);
        int err = errno;
        uint64_t generation = service.generation;
        int enabled = service.active;
        service.client = fd;
        pthread_mutex_unlock(&lock);
        if (fd < 0) {
            if (err != EINTR && err != ECONNABORTED && err != EAGAIN && err != EWOULDBLOCK)
                (void)poll(&waits[1], 1, 100);
            continue;
        }
        if (enabled && configure(fd) == 0) serve(fd, generation);
        pthread_mutex_lock(&lock);
        service.client = -1;
        close(fd);
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

/* Caller holds lock. Reject queued clients as well as the live client.
   No network or GPU wait may hold the lifecycle state lock. */
static void disconnect_locked(void) {
    ++service.generation;
    if (service.client >= 0) shutdown(service.client, SHUT_RDWR);
    for (int i = 0; i < 8; ++i) {
        int pending = accept(service.server, NULL, NULL);
        if (pending < 0) break;
        close(pending);
    }
}

void glink_set_active(int active) {
    pthread_mutex_lock(&lock);
    if (service.server >= 0 && !service.stopping && service.active != !!active) {
        disconnect_locked();
        service.active = !!active;
    }
    pthread_mutex_unlock(&lock);
}

void glink_reset(void) {
    pthread_mutex_lock(&lock);
    if (service.server >= 0 && !service.stopping) disconnect_locked();
    pthread_mutex_unlock(&lock);
}

static void close_locked(void) {
    close(service.wake[0]);
    if (service.wake[1] >= 0) close(service.wake[1]);
    close(service.server);
    service.server = -1;
    unlink(service.path);
}

void glink_stop(void) {
    pthread_mutex_lock(&lifecycle);
    pthread_mutex_lock(&lock);
    if (service.server >= 0) {
        service.stopping = 1;
        service.active = 0;
        disconnect_locked();
        /* EOF wakes poll even on Darwin, where shutdown of a listening
           socket is not a portable way to interrupt accept. */
        close(service.wake[1]);
        service.wake[1] = -1;
        pthread_mutex_unlock(&lock);
        pthread_join(service.thread, NULL);
        pthread_mutex_lock(&lock);
        close_locked();
    }
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&lifecycle);
}

int glink_start(const char *path) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (!path || !*path || strlen(path) >= sizeof address.sun_path) return -1;
    strcpy(address.sun_path, path);
#ifdef __APPLE__
    address.sun_len = sizeof address;
#endif
    pthread_mutex_lock(&lifecycle);
    pthread_mutex_lock(&lock);
    int result = -1;
    if (service.server >= 0) goto done;
    struct stat old;
    if (lstat(path, &old) == 0) {
        if (!S_ISSOCK(old.st_mode) || old.st_uid != geteuid() || unlink(path) != 0) goto done;
    } else if (errno != ENOENT) goto done;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) goto done;
    if (configure(fd) || bind(fd, (struct sockaddr *)&address, sizeof address)) {
        close(fd);
        goto done;
    }
    if (chmod(path, 0600) || listen(fd, 2) || pipe(service.wake)) {
        close(fd);
        unlink(path);
        goto done;
    }
    fcntl(service.wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(service.wake[1], F_SETFD, FD_CLOEXEC);
    service.server = fd;
    service.active = service.stopping = 0;
    strcpy(service.path, path);
    if (pthread_create(&service.thread, NULL, worker, NULL) != 0) close_locked();
    else result = 0;
done:
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&lifecycle);
    return result;
}
