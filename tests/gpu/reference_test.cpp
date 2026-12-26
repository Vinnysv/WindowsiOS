// SPDX-License-Identifier: GPL-2.0-or-later
// CPU-side oracle for the guest's actual wire records. No renderer or timing.
#include "gpu_validate.h"
#include "link_scene.hpp"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
#define CHECK(ok) do { if (!(ok)) { std::fprintf(stderr, "reference:%d %s\n", __LINE__, #ok); std::abort(); } } while(0)
template<class T> T load(const Bytes& b, size_t pos) {
    CHECK(pos <= b.size() && sizeof(T) <= b.size()-pos);
    T obj;
    std::memcpy(&obj, b.data()+pos, sizeof(obj));
    return obj;
}
void near(double a, double b) { CHECK(std::abs(a-b) < 3e-6); }

// Exercise SceneBatch directly, without a network or a GPU. The recorder
// stores packets and checks read requests against their resource metadata.
struct Recorder {
    GLState state{};
    std::array<Bytes,GLINK_SLOTS> resources;
    Bytes draws;
    unsigned uploads=0, dispatches=0;
    Recorder() { send(GL_HELLO); }
    GLReply send(uint32_t op, uint32_t slot=0, uint32_t count=0, uint32_t flags=0,
                 const void* src=nullptr, size_t bytes=0) {
        GLRequest req{GLINK_MAGIC,GLINK_VERSION,op,state.sequence+1,
                      static_cast<uint32_t>(bytes),slot,count,flags};
        auto p=static_cast<const uint8_t*>(src);
        GLState next{};
        CHECK(glink_validate(&state,&req,p,&next)==GL_OK);
        state=next;
        auto& buf=resources[slot];
        switch (op) {
        case GL_VERTEX: case GL_STATES: buf.assign(p,p+bytes); break;
        case GL_TEXTURE: buf.assign(p+sizeof(GLImage),p+bytes); break;
        case GL_DRAW: draws.assign(p,p+bytes); break;
        case GL_UPLOAD:
            CHECK(bytes==count*buf.size());
            for (unsigned i=0; i<count; ++i) {
                std::memcpy(buf.data(),p+i*buf.size(),buf.size());
                CHECK(!std::memcmp(buf.data(),p,buf.size()));
                ++uploads;
            }
            break;
        case GL_DISPATCH:
            CHECK(slot==linkgpu::StatesSlot);
            dispatches += count;
            break;
        default: break;
        }
        return {};
    }
    Bytes read(uint32_t op, uint32_t slot=0) {
        CHECK(op==GL_READ_TEXTURE && slot==linkgpu::UploadSlot);
        send(op,slot);
        return resources[slot];
    }
};
using Client=linkgpu::SceneBatch<Recorder>;

// Evaluate a roof corner at UV (0,0) where linear clamp selects exactly
// the first texel. Golden clip coordinates and RGB are fixed independently
// of the guest transform encoder and the runtime shader compiler.
struct Golden {
    unsigned frame, tower;
    double x,y,z,r,g,b;
};
constexpr Golden roofs[]={
    {0,0,      -.882679536,-.547660542,.330379488,.460956420,.345717315,.184382568},
    {75,142,   -.082750894,-.734047487,.234834213,.474012446,.355509334,.189604978},
    {431,575,  -.588073952, .693755272,.716728870,.408162731,.306122049,.163265093},
    {599,278,   .103789782,-.118425274,.448559149,.444807461,.333605596,.177922985},
};
void geometry(Recorder& c,Client& client) {
    for(auto job:{gfx::City,gfx::Calls,gfx::HD}) for(auto g:roofs) {
        client.submit(job,g.frame,1);
        const auto p=load<GLPass>(c.draws,0);
        CHECK(p.mode==GL_WORLD && p.ranges==(job==gfx::Calls?576u:1u));
        CHECK(p.width==(job==gfx::HD?1280u:640u) && p.height*16==p.width*9);
        unsigned end=0;
        for(unsigned k=0;k<p.ranges;k++){
            auto range=load<GLRange>(c.draws,sizeof(p)+k*sizeof(GLRange));
            CHECK(range.first==end && range.count==20736u/p.ranges);
            end+=range.count;
        }
        CHECK(end==20736 && c.resources[p.vertex].size()==end*sizeof(gfx::Vertex));
        const auto v=load<gfx::Vertex>(c.resources[p.vertex],(36*g.tower+24)*sizeof(gfx::Vertex));
        CHECK(v.p.w==0 && v.n.w==0 && p.params[2]==0);
        double a=p.params[0],b=p.params[1];
        double z=a*v.p.z-b*v.p.x;
        near(1.14*(a*v.p.x+b*v.p.z),g.x);
        near(1.59*(v.p.y-.11)+1.01*z,g.y);
        near(.5+.4*z-.25*v.p.y,g.z);
        double dot=.36*v.n.x+.8*v.n.y-.48*v.n.z;
        double gain=(.36+.64*std::clamp(dot,0.,1.))*(1.-.27*g.z)/255;
        auto& tex=c.resources[p.texture];
        near(gain*v.c.x*tex.at(0),g.r);
        near(gain*v.c.y*tex.at(1),g.g);
        near(gain*v.c.z*tex.at(2),g.b);
        c.send(GL_READ_COLOR);
    }
    client.submit(gfx::Fill,0,1);
    auto pass=load<GLPass>(c.draws,0);
    auto range=load<GLRange>(c.draws,sizeof(pass));
    CHECK(pass.mode==GL_QUADS && pass.params[2]==2 && range.count==36);
    // Both UV coordinates at texel 20, inside the lighter checker region.
    std::array<double,3> rgb{pass.clear[0],pass.clear[1],pass.clear[2]};
    for(unsigned i=0;i<range.count;i+=6){
        auto v=load<gfx::Vertex>(c.resources[pass.vertex],(range.first+i)*sizeof(gfx::Vertex));
        std::array<double,3> tint{v.c.x,v.c.y,v.c.z};
        for(unsigned k=0;k<3;k++){
            double texel=c.resources[pass.texture].at((20*512+20)*4+k)/255.;
            rgb[k]+=v.c.w*(texel*tint[k]-rgb[k]);
        }
    }
    near(rgb[0],.588572447);near(rgb[1],.452958451);near(rgb[2],.829375456);
}

void upload(Recorder& c,Client& client) {
    // Distinct colour channels and row boundaries expose stale data,
    // swizzles and off-by-one errors hidden by the grayscale scene texture.
    for(unsigned i=0;i<client.data.pixels.size();++i)
        client.data.pixels[i]=0x7b000000u | (i&255u) | (((i/512)&255u)<<8) | (((i*17)&255u)<<16);
    client.submit(gfx::Upload,9,4);
    auto readback=client.read(gfx::Upload);
    CHECK(c.uploads==4 && readback.size()==512*512*4);
    for(unsigned i=0;i<readback.size()/4;++i){
        CHECK(readback[4*i]==i%256 && readback[4*i+1]==i/512%256);
        CHECK(readback[4*i+2]==i*17%256 && readback[4*i+3]==123);
    }
    CHECK(c.resources[linkgpu::TextureSlot]!=readback);
}

void compute(Recorder& c,Client& client){
    client.submit(gfx::Compute,0,4);
    CHECK(c.dispatches==4);
    c.send(GL_READ_STATES,linkgpu::StatesSlot);
    // An independent double-precision affine matrix raised to power 32.
    // Compare all four output components with the native reference helper.
    using Matrix=std::array<std::array<double,5>,5>;
    Matrix m{{{{.87,-.31,.016,0,0}},{{.31,.87,0,.016,0}},
              {{0,0,.991,0,.011}},{{0,0,0,.987,.013}},{{0,0,0,0,1}}}};
    for(int step=0;step<5;step++) {
        Matrix squared{};
        for(int i=0;i<5;i++)for(int j=0;j<5;j++)for(int k=0;k<5;k++)
            squared[i][j]+=m[i][k]*m[k][j];
        m=squared;
    }
    auto& buf=c.resources[linkgpu::StatesSlot];
    CHECK(buf.size()==65536*sizeof(gfx::V4));
    for(unsigned id=0;id<65536;++id) {
        auto v=load<gfx::V4>(buf,id*sizeof(gfx::V4));
        double in[]={v.x,v.y,v.z,v.w,1};
        auto result=gfx::iterate(client.data.states[id]);
        double out[]={result.x,result.y,result.z,result.w};
        for(int i=0;i<4;i++){
            double value=0;
            for(int j=0;j<5;j++)value+=m[i][j]*in[j];
            near(value,out[i]);
        }
    }
}
} // namespace
int main(){
    Recorder capture;
    Client client(capture);
    geometry(capture,client);
    upload(capture,client);
    compute(capture,client);
    std::puts("CPU packet reference passed: shading, range coverage, RGBA bytes and 65536 compute states");
}
