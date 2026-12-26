// SPDX-License-Identifier: GPL-2.0-or-later
// Protocol correctness only. The loopback peer does no rendering and returns
// sentinel bytes instead of images or compute results. Never report FPS here.
#include "link_scene.hpp"
#include "gpu_validate.h"
#include <cstdlib>
#include <cstdio>
#include <thread>

namespace {
using namespace linkgpu;
using Bytes = std::vector<uint8_t>;

#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "guest_test line %d: %s\n", __LINE__, #x); \
    std::abort(); \
} } while (0)

void transfer(int fd, void *data, size_t n, bool writing) {
    char *p = static_cast<char *>(data);
    while (n) {
        const size_t chunk = std::min(n, size_t(writing ? 4051 : 7901));
        ssize_t r = writing ? send(fd,p,chunk,MSG_NOSIGNAL) : recv(fd,p,chunk,0);
        if (r == -1 && errno == EINTR) continue;
        CHECK(r>0);
        p+=r;
        n-=size_t(r);
    }
}

// An ephemeral loopback listener, never the virtual network's actual endpoint.
template<class Peer, class Guest>
void session(Peer peer, Guest guest) {
    int listener=socket(AF_INET,SOCK_STREAM,0);
    CHECK(listener>=0);
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    CHECK(bind(listener,reinterpret_cast<sockaddr*>(&addr),sizeof addr)==0);
    socklen_t size=sizeof addr;
    CHECK(getsockname(listener,reinterpret_cast<sockaddr*>(&addr),&size)==0);
    CHECK(listen(listener,1)==0);
    std::thread server([&]{
        int fd=accept(listener,nullptr,nullptr);
        CHECK(fd>=0);
        int one=1;
        CHECK(setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof one)==0);
        peer(fd);
        close(fd);
    });
    guest(ntohs(addr.sin_port));
    server.join();
    close(listener);
}

struct Reader {
    int fd;
    GLState state{};
    GLRequest req{};
    Bytes payload{};
    void receive(uint32_t op=0) {
        transfer(fd,&req,sizeof req,false);
        CHECK((!op || req.op==op) && req.bytes<=GLINK_LIMIT);
        payload.resize(req.bytes);
        if(req.bytes) transfer(fd,payload.data(),payload.size(),false);
        GLState next{};
        CHECK(glink_validate(&state,&req,payload.data(),&next)==GL_OK);
        state=next;
    }
    GLReply header() const {
        GLReply r{};
        r.magic=GLINK_MAGIC;
        r.version=GLINK_VERSION;
        r.sequence=req.sequence;
        r.completed=req.op==GL_DRAW||req.op==GL_UPLOAD||req.op==GL_DISPATCH ? req.count : 1;
        return r;
    }
    void acknowledge(size_t n=0) const {
        auto r=header();
        r.bytes=uint32_t(n);
        r.flags=req.flags;
        transfer(fd,&r,5,true);
        transfer(fd,reinterpret_cast<char*>(&r)+5,sizeof r-5,true);
        if(n){
            Bytes marker(n,uint8_t(req.sequence));
            marker.back()^=0xff;
            transfer(fd,marker.data(),n,true);
        }
    }
    template<class T> T field(size_t& pos) const {
        T value;
        CHECK(pos+sizeof value<=payload.size());
        std::memcpy(&value,payload.data()+pos,sizeof value);
        pos+=sizeof value;
        return value;
    }
    template<class T> void contents(size_t& pos,const std::vector<T>& expected) const {
        size_t bytes=expected.size()*sizeof(T);
        CHECK(pos+bytes<=payload.size());
        CHECK(!std::memcmp(payload.data()+pos,expected.data(),bytes));
        pos+=bytes;
    }
};

void validate_scenes(int fd){
    Reader peer{fd};
    const GLRequest& r=peer.req;
    gfx::Data expected;
    peer.receive(GL_HELLO);
    peer.acknowledge();
    // No assumptions on setup order. Every resource must arrive exactly once.
    unsigned installed=0;
    for(int i=0;i<6;i++){
        peer.receive();
        CHECK(r.slot<6 && !(installed & (1u<<r.slot)));
        installed |= 1u<<r.slot;
        size_t pos=0;
        switch(r.slot){
        case ScrollSlot: peer.contents(pos,expected.scroll); break;
        case CitySlot: peer.contents(pos,expected.city); break;
        case FillSlot: peer.contents(pos,expected.fill); break;
        case TextureSlot:
        case UploadSlot: {
            auto im=peer.field<GLImage>(pos);
            CHECK(im.width==gfx::side && im.height==gfx::side);
            peer.contents(pos,expected.pixels);
            break;
        }
        case StatesSlot: peer.contents(pos,expected.states); break;
        default: CHECK(false);
        }
        CHECK(pos==r.bytes);
        peer.acknowledge();
    }
    CHECK(installed==63);
    for(unsigned i=0;i<gfx::Count;i++){
        auto job=gfx::Job(i);
        auto scene=gfx::scenes[i];
        const bool world=job==gfx::City||job==gfx::HD||job==gfx::Calls;
        auto slot=world ? CitySlot : job==gfx::Scroll ? ScrollSlot : FillSlot;
        for(unsigned n : {1u,4u}){
            peer.receive(job==gfx::Compute?GL_DISPATCH:job==gfx::Upload?GL_UPLOAD:GL_DRAW);
            CHECK(r.count==n);
            size_t pos=0;
            if(job==gfx::Upload){
                CHECK(r.slot==UploadSlot);
                expected.pixels[19]^=n;
                for(unsigned k=0;k<n;k++) peer.contents(pos,expected.pixels);
            }else if(job==gfx::Compute){
                CHECK(r.slot==StatesSlot && peer.state.output_ready[r.slot]);
            }else{
                CHECK(r.flags==(n==1?GL_SHOW:0));
                for(unsigned k=0;k<n;k++){
                    auto p=peer.field<GLPass>(pos);
                    CHECK(p.width==scene.width && p.height==scene.height);
                    CHECK(p.mode==(world?GL_WORLD:GL_QUADS) && p.vertex==slot && p.texture==TextureSlot);
                    auto t=gfx::params(job,81+k);
                    CHECK(!std::memcmp(&t,p.params,sizeof t));
                    CHECK(p.ranges==(job==gfx::Calls ? 576u : 1u));
                    unsigned offset=0;
                    for(unsigned j=0;j<p.ranges;j++){
                        auto range=peer.field<GLRange>(pos);
                        CHECK(range.first==offset && (p.ranges==1 || range.count==36));
                        offset+=range.count;
                    }
                    CHECK(offset==peer.state.slots[slot].count);
                }
            }
            CHECK(pos==r.bytes);
            peer.acknowledge();
        }
        peer.receive(job==gfx::Compute?GL_READ_STATES:job==gfx::Upload?GL_READ_TEXTURE:GL_READ_COLOR);
        if(job==gfx::Compute)CHECK(r.slot==StatesSlot);
        if(job==gfx::Upload)CHECK(r.slot==UploadSlot);
        peer.acknowledge(job==gfx::Compute?gfx::cells*sizeof(gfx::V4):scene.width*scene.height*4);
    }
    peer.receive(GL_HIDE);
    peer.acknowledge();
    for(unsigned i=0;i<6;i++){
        peer.receive(GL_RELEASE);
        peer.acknowledge();
    }
    CHECK(peer.state.bytes==0);
}

void submit_scenes(uint16_t port){
    Client client(port);
    Scenes s(client);
    unsigned sequence=7;
    for(unsigned i=0;i<gfx::Count;i++){
        auto j=gfx::Job(i);
        for(unsigned n : {1u,4u}){
            if(j==gfx::Upload)s.data.pixels[19]^=n;
            bool show=n==1 && j!=gfx::Compute && j!=gfx::Upload;
            auto result=s.submit(j,81,n,show);
            CHECK(result.completed==n && result.sequence==++sequence);
            CHECK(result.flags==(show?GL_SHOW:0));
        }
        auto out=s.read(j);
        CHECK(!out.empty());
        ++sequence;
        CHECK(out.back()==(sequence^0xffu));
        CHECK(std::all_of(out.begin(),out.end()-1,[&](uint8_t b){return b==sequence;}));
    }
    client.send(GL_HIDE);
    for(unsigned i=0;i<6;i++)client.send(GL_RELEASE,i);
}

void invalid_ack(unsigned fault){
    session([&](int fd){
        Reader peer{fd};
        peer.receive(GL_HELLO);peer.acknowledge();
        peer.receive(GL_HIDE);
        GLReply r=peer.header();
        if(fault==0) r.sequence--;
        if(fault==1) r.completed=0;
        if(fault==2) r.bytes=1;
        if(fault==3) r.status=GL_INACTIVE;
        if(fault==4) r.version++;
        transfer(fd,&r,fault==5?sizeof r-1:sizeof r,true);
    },[](uint16_t port){
        Client client(port);
        for(int i=0;i<2;i++){
            bool rejected=false;
            try{client.send(GL_HIDE);}catch(const std::runtime_error&){rejected=true;}
            CHECK(rejected);
        }
    });
}
} // namespace

int main(){
    alarm(30);
    session(validate_scenes,submit_scenes);
    for(unsigned i=0;i<6;i++)invalid_ack(i);
    std::puts("Guest loopback: seven workloads, full uploads, 576 draw ranges, readback and six ACK error paths passed");
}
