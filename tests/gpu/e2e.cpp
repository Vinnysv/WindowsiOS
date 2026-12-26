// SPDX-License-Identifier: GPL-2.0-or-later
// Linux integration test. Only SLIRP (loopback relay) and the Apple renderer
// (recording sink) are replaced. This never simulates GPU performance.
#include "link_scene.hpp"
#include "gpu_validate.h"
#include <sys/un.h>
#include <thread>
#include <cstdlib>
#include <cstdio>

namespace {
using namespace linkgpu;
constexpr unsigned frame = 123;
constexpr unsigned passes = 2;
void check(bool value, const char* reason) {
    if (!value) {
        std::fprintf(stderr, "GPU integration test failed: %s\n", reason);
        std::abort();
    }
}

// Simulate the address adapter only. Both endpoints see a normal stream,
// including short reads for multi-megabyte uploads and readbacks.
void relay(int listener, const sockaddr_un& path) {
    int guest = accept(listener, nullptr, nullptr);
    int host = socket(AF_UNIX, SOCK_STREAM, 0);
    check(guest >= 0 && host >= 0, "relay sockets");
    close(listener);
    check(!connect(host, reinterpret_cast<const sockaddr*>(&path), sizeof path), "private transport");
    pollfd fds[2] = {{guest, POLLIN, 0}, {host, POLLIN, 0}};
    char fragment[2053];
    for (;;) {
        int rc = poll(fds, 2, 10000);
        if (rc < 0 && errno == EINTR) continue;
        check(rc > 0, "relay timeout");
        int from = fds[0].revents ? 0 : 1;
        auto n = recv(fds[from].fd, fragment, sizeof fragment, 0);
        if (n < 0 && errno == EINTR) continue;
        check(n >= 0, "relay receive");
        if (!n) break;
        for (ssize_t done = 0; done < n;) {
            auto sent = send(fds[1-from].fd, fragment+done, size_t(n-done), MSG_NOSIGNAL);
            if (sent < 0 && errno == EINTR) continue;
            check(sent > 0, "relay write");
            done += sent;
        }
    }
    close(guest);
    close(host);
}

struct Recorder {
    GLState state{};
    gfx::Data expected;
    unsigned operations = 0;
    bool closed = false;
    void record(const GLRequest& request, const uint8_t* p) {
        unsigned job = operations / passes;
        unsigned count = operations % passes ? gfx::batch : 1;
        check(request.count == count && job < gfx::Count, "batch size or ordering");
        if (job == gfx::Compute) {
            check(request.op == GL_DISPATCH && request.slot == StatesSlot, "compute input");
        } else if (job == gfx::Upload) {
            check(request.op == GL_UPLOAD && request.slot == UploadSlot, "upload slot");
            for (unsigned k=0; k<count; ++k) {
                const size_t size = expected.pixels.size()*sizeof(unsigned);
                check(!std::memcmp(p+k*size,expected.pixels.data(),size), "full texture upload");
            }
        } else {
            check(request.op == GL_DRAW, "draw opcode");
            const auto& spec = gfx::scenes[job];
            for (unsigned k=0; k<count; ++k) {
                GLPass cmd;
                std::memcpy(&cmd,p,sizeof cmd);
                p += sizeof cmd;
                auto t = gfx::params(gfx::Job(job),frame+k);
                check(!std::memcmp(&t,cmd.params,sizeof t), "frame parameters");
                check(cmd.width == spec.width && cmd.height == spec.height, "target dimensions");
                unsigned slot = job == gfx::Scroll ? ScrollSlot : job == gfx::Fill ? FillSlot : CitySlot;
                check(cmd.vertex == slot && cmd.texture == TextureSlot, "mesh bindings");
                check(cmd.mode == (slot == CitySlot ? GL_WORLD : GL_QUADS), "pipeline");
                check(cmd.ranges == (job == gfx::Calls ? gfx::towers : 1), "draw count");
                const unsigned stride = state.slots[slot].count / cmd.ranges;
                for (unsigned i=0; i<cmd.ranges; ++i) {
                    GLRange r;
                    std::memcpy(&r,p,sizeof r);
                    p += sizeof r;
                    check(r.first == i*stride && r.count == stride, "ordered draw range");
                }
            }
        }
        ++operations;
    }
} recorder;

// A readback pattern authenticates routing and response boundaries only.
uint8_t marker(unsigned seq, unsigned i) { return uint8_t(seq*71u + i*31u + (i>>12)); }
} // namespace

extern "C" void* glink_open() { return &recorder; }
extern "C" void glink_close(void* ctx) {
    check(ctx==&recorder, "close session");
    recorder.closed = true;
}
extern "C" void glink_handle(void* ctx, const GLRequest* req, const uint8_t* in,
                            GLReply* result, uint8_t* out) {
    check(ctx==&recorder && req->sequence==result->sequence, "session and sequence");
    GLState next{};
    result->status=glink_validate(&recorder.state,req,in,&next);
    if (result->status != GL_OK) return;
    result->completed=1;
    const gfx::Data& data=recorder.expected;
    switch(req->op) {
    case GL_VERTEX: {
        const auto& mesh=req->slot==ScrollSlot ? data.scroll : req->slot==CitySlot ? data.city : data.fill;
        check(req->count==mesh.size() && !std::memcmp(in,mesh.data(),req->bytes), "vertex contents");
        break;
    }
    case GL_TEXTURE:
        check(req->bytes==sizeof(GLImage)+data.pixels.size()*4 &&
              !std::memcmp(in+sizeof(GLImage),data.pixels.data(),req->bytes-sizeof(GLImage)), "texture contents");
        break;
    case GL_STATES:
        check(req->count==data.states.size() && !std::memcmp(in,data.states.data(),req->bytes), "state contents");
        break;
    case GL_DRAW: case GL_DISPATCH: case GL_UPLOAD:
        recorder.record(*req,in);
        result->completed=req->count;
        break;
    case GL_READ_COLOR: result->bytes=next.width*next.height*4; break;
    case GL_READ_STATES: result->bytes=next.slots[req->slot].count*16; break;
    case GL_READ_TEXTURE: result->bytes=next.slots[req->slot].bytes; break;
    default: break;
    }
    for (uint32_t i=0; i<result->bytes; ++i) out[i]=marker(req->sequence,i);
    recorder.state=next;
}

int main() {
    alarm(30);
    char root[]="/tmp/glink-test-XXXXXX";
    check(mkdtemp(root)!=nullptr, "test directory");
    sockaddr_un path{};
    path.sun_family=AF_UNIX;
    std::snprintf(path.sun_path,sizeof path.sun_path,"%s/s",root);
    check(!glink_start(path.sun_path), "private listener");
    glink_set_active(1);

    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    socklen_t n=sizeof addr;
    int fd=socket(AF_INET,SOCK_STREAM,0);
    check(fd>=0 && !bind(fd,reinterpret_cast<sockaddr*>(&addr),n) &&
          !getsockname(fd,reinterpret_cast<sockaddr*>(&addr),&n) && !listen(fd,1), "local test socket");
    std::thread bridge(relay,fd,path);
    unsigned seq=7; // hello, three meshes, two textures, one state buffer
    {
        linkgpu::Client client(ntohs(addr.sin_port));
        linkgpu::Scenes scenes(client);
        for (unsigned job=0; job<gfx::Count; ++job) {
            auto j=gfx::Job(job);
            for (unsigned count : {1u,unsigned(gfx::batch)}) {
                auto ack=scenes.submit(j,frame,count);
                check(ack.sequence==++seq && ack.completed==count, "completion identity");
            }
            auto data=scenes.read(j);
            ++seq;
            unsigned size=j==gfx::Compute ? gfx::cells*16 : gfx::scenes[j].width*gfx::scenes[j].height*4;
            check(data.size()==size, "readback length");
            for (unsigned i=0; i<size; ++i) check(data[i]==marker(seq,i), "readback integrity");
        }
        check(client.send(GL_RELEASE,linkgpu::StatesSlot).sequence==++seq, "release identity");
        bool rejected=false;
        try { scenes.submit(gfx::Compute,frame,1); }
        catch(const std::runtime_error& e) {
            rejected=std::string(e.what()).find("server status")!=std::string::npos;
        }
        check(rejected, "stale resource rejection");
    }
    bridge.join();
    glink_stop();
    check(recorder.closed && recorder.state.sequence==seq && recorder.operations==gfx::Count*passes,
          "session cleanup and sequence");
    check(!rmdir(root), "test cleanup");
    alarm(0);
    std::puts("GPU transport integration passed: 7 workloads, single and batched commands, recording backend only");
}
