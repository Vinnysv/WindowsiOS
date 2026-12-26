// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise the production AF_UNIX worker with a CPU-only recording backend.
   No networking outside the test directory, Metal device or guest needed. */
#define _POSIX_C_SOURCE 200809L
#include "gpu_link.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "server_test.c:%d %s failed (errno %d)\n",__LINE__,#x,errno); \
    abort(); \
} } while (0)

enum { PIXELS = 256 * 256 * 4 };
static struct sockaddr_un address = { .sun_family = AF_UNIX };
static unsigned opened, closed, uploads;
typedef struct {
    uint32_t next;
    int filled;
    uint8_t pixels[PIXELS];
} Recording;

/* Only the worker touches these counters until glink_stop joins it. */
void *glink_open(void) {
    CHECK(opened == closed);
    Recording *s = calloc(1, sizeof *s);
    CHECK(s);
    ++opened;
    s->next = 1;
    return s;
}

void glink_handle(void *session, const GLRequest *req, const uint8_t *in,
                  GLReply *reply, uint8_t *out) {
    Recording *s = session;
    CHECK(req->sequence == s->next++);
    CHECK(reply->magic == GLINK_MAGIC && reply->version == GLINK_VERSION);
    CHECK(reply->sequence == req->sequence && !reply->bytes);
    reply->completed = 1;
    switch (req->op) {
    case GL_HELLO:
        CHECK(req->sequence == 1 && !s->filled);
        break;
    case GL_TEXTURE:
        CHECK(req->bytes == sizeof(GLImage) + PIXELS);
        CHECK(!s->filled);
        memcpy(s->pixels,in + sizeof(GLImage),PIXELS);
        s->filled = 1;
        ++uploads;
        break;
    case GL_READ_TEXTURE:
        CHECK(s->filled && !req->bytes);
        reply->bytes = PIXELS;
        memcpy(out,s->pixels,PIXELS);
        break;
    case GL_HIDE:
        break;
    case GL_RELEASE:
        /* An error must suppress even an incorrectly populated payload. */
        reply->status = GL_RESOURCE;
        reply->bytes = 4;
        break;
    case GL_READ_COLOR:
        reply->bytes = GLINK_LIMIT + 1;
        break;
    default:
        CHECK(0);
    }
}

void glink_close(void *session) {
    CHECK(opened == closed + 1 && session);
    free(session);
    ++closed;
}

static int connect_local(void) {
    int fd = socket(AF_UNIX,SOCK_STREAM,0);
    CHECK(fd >= 0);
    struct timeval timeout = { .tv_sec = 3 };
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout));
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout));
    CHECK(!connect(fd,(struct sockaddr *)&address,sizeof address));
    return fd;
}

static void write_all(int fd, const void *bytes, size_t count) {
    const uint8_t *p = bytes;
    while (count) {
        ssize_t n = send(fd,p,count,0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0);
        p += n;
        count -= (size_t)n;
    }
}

static void read_all(int fd, void *bytes, size_t count) {
    uint8_t *p = bytes;
    while (count) {
        ssize_t n = recv(fd,p,count,0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0);
        p += n;
        count -= (size_t)n;
    }
}

static void disconnected(int fd) {
    char c;
    ssize_t n = recv(fd,&c,1,0);
    CHECK(n == 0 || (n < 0 && errno == ECONNRESET));
    close(fd);
}

static GLRequest request(uint32_t op,uint32_t seq) {
    return (GLRequest){.magic=GLINK_MAGIC,.version=GLINK_VERSION,.op=op,.sequence=seq};
}

static void expect(int fd,uint32_t sequence,uint32_t status,uint32_t bytes) {
    GLReply r;
    read_all(fd,&r,sizeof r);
    CHECK(r.magic == GLINK_MAGIC && r.version == GLINK_VERSION);
    CHECK(r.status == status && r.sequence == sequence && r.bytes == bytes);
    CHECK(r.completed == (status == GL_OK));
}

static int handshake(void) {
    int fd = connect_local();
    GLRequest h = request(GL_HELLO,1);
    write_all(fd,&h,1);
    nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    write_all(fd,(const uint8_t *)&h+1,sizeof h-1);
    expect(fd,1,GL_OK,0);
    return fd;
}

static void reject(int fd,GLRequest req,uint32_t status) {
    write_all(fd,&req,sizeof req);
    expect(fd,req.sequence,status,0);
    disconnected(fd);
}

static void roundtrip(void) {
    int fd = handshake();
    glink_set_active(1); /* already active: do not drop the client */
    GLRequest texture = request(GL_TEXTURE,2);
    GLImage image = {256,256};
    texture.bytes = sizeof image + PIXELS;
    static uint8_t payload[PIXELS], result[PIXELS];
    for (unsigned i=0;i<PIXELS;++i) payload[i] = (uint8_t)(i*43u + i/251u);
    write_all(fd,&texture,sizeof texture);
    write_all(fd,&image,sizeof image);
    write_all(fd,payload,13);
    nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    write_all(fd,payload+13,PIXELS-13);
    GLRequest pair[] = {request(GL_READ_TEXTURE,3),request(GL_HIDE,4)};
    write_all(fd,pair,sizeof pair);
    expect(fd,2,GL_OK,0);
    expect(fd,3,GL_OK,PIXELS);
    read_all(fd,result,sizeof result);
    CHECK(!memcmp(payload,result,sizeof result));
    expect(fd,4,GL_OK,0);
    reject(fd,request(GL_HIDE,4),GL_INVALID);
}

int main(void) {
    alarm(20);
    signal(SIGPIPE,SIG_IGN);
    char dir[] = "/tmp/glink.XXXXXX";
    CHECK(mkdtemp(dir));
#ifdef __APPLE__
    address.sun_len=sizeof address;
#endif
    int len=snprintf(address.sun_path,sizeof address.sun_path,"%s/test",dir);
    CHECK(len > 0 && (size_t)len < sizeof address.sun_path);
    FILE *file=fopen(address.sun_path,"wb");
    CHECK(file && !fclose(file));
    CHECK(glink_start(address.sun_path) == -1);
    struct stat st;
    CHECK(!lstat(address.sun_path,&st) && S_ISREG(st.st_mode));
    CHECK(!unlink(address.sun_path));
    CHECK(!glink_start(address.sun_path));
    CHECK(glink_start(address.sun_path) == -1);
    CHECK(!lstat(address.sun_path,&st) && S_ISSOCK(st.st_mode) && !(st.st_mode&0077));
    disconnected(connect_local());
    glink_set_active(1);
    roundtrip();

    GLRequest q=request(GL_HELLO,1);
    q.magic=0;
    reject(connect_local(),q,GL_INVALID);
    q=request(GL_HELLO,1); q.version++;
    reject(connect_local(),q,GL_INVALID);
    reject(connect_local(),request(GL_HIDE,1),GL_INVALID);
    q=request(GL_TEXTURE,2); q.bytes=GLINK_LIMIT+1;
    reject(handshake(),q,GL_INVALID);
    reject(handshake(),request(GL_RELEASE,2),GL_RESOURCE);
    reject(handshake(),request(GL_READ_COLOR,2),GL_FAILED);

    /* All partial messages must be discarded on close, suspend or reset. */
    q.bytes=sizeof(GLImage)+PIXELS;
    int fd=handshake();
    write_all(fd,&q,sizeof q);
    write_all(fd,&q,7);
    close(fd);
    fd=handshake();
    write_all(fd,&q,sizeof q);
    int pending=connect_local();
    glink_set_active(0);
    disconnected(fd);
    disconnected(pending);
    disconnected(connect_local());
    glink_set_active(1);
    fd=handshake();
    write_all(fd,&q,5);
    pending=connect_local();
    glink_reset();
    disconnected(fd);
    disconnected(pending);
    roundtrip();
    fd=handshake();
    glink_stop();
    disconnected(fd);
    glink_stop();
    CHECK(lstat(address.sun_path,&st) == -1 && errno == ENOENT);
    CHECK(opened == closed && uploads == 2);

    CHECK(!glink_start(address.sun_path));
    disconnected(connect_local());
    glink_set_active(1);
    roundtrip();
    glink_stop();
    CHECK(opened == closed && uploads == 3);
    CHECK(!rmdir(dir));
    printf("Local GPU transport: %u sessions, split payloads, lifecycle and errors passed (mock backend)\n",opened);
    return 0;
}
