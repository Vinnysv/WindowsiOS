// SPDX-License-Identifier: GPL-2.0-or-later
// Validate the live demo's actual guest assets and wire commands without
// requiring a GPU. These checks make no claims about rendering or speed.
#include "gpu_validate.h"
#include "link_content.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace {
void check(bool ok, const char *what) {
    if (!ok) {
        std::fprintf(stderr, "Demo content failed: %s\n", what);
        std::exit(1);
    }
}

struct Session {
    GLState state{};
    void send(uint32_t op, uint32_t slot = 0, uint32_t count = 0, const void *data = nullptr,
              size_t bytes = 0, uint32_t expected = GL_OK) {
        check(bytes <= GLINK_LIMIT, "packet size");
        GLRequest req{GLINK_MAGIC, GLINK_VERSION, op, state.sequence + 1, uint32_t(bytes), slot,
                      count, op == GL_DRAW ? uint32_t(GL_SHOW) : 0u};
        GLState next{};
        uint32_t result = glink_validate(&state, &req, static_cast<const uint8_t*>(data), &next);
        check(result == expected, "unexpected validator response");
        if (result == GL_OK) state = next;
    }
};

struct Packet {
    GLPass pass;
    GLRange range;
};
static_assert(sizeof(Packet) == sizeof(GLPass) + sizeof(GLRange));

// Apply the position part of the shader to check that a movement changes
// visible geometry. No pixel readback or timing is synthesized here.
void check_view(const std::vector<gfx::Vertex>& vertices, const GLPass& a, const GLPass& b) {
    auto project = [](gfx::V4 p, const GLPass& pass) {
        auto t = pass.params;
        if (pass.mode == GL_QUADS) return gfx::V4{p.x, p.y+t[3], 0, 1};
        float z = p.z*t[0]-p.x*t[1];
        return gfx::V4{(p.x*t[0]+p.z*t[1])*1.14f, (p.y-.11f)*1.59f+z*1.01f,
                       .5f+z*.4f-p.y*.25f, 1};
    };
    size_t moved = 0;
    float visible_area = 0;
    for (size_t i=0; i<vertices.size(); i+=3) {
        const auto p = project(vertices[i].p,a), q = project(vertices[i+1].p,a),
                   r = project(vertices[i+2].p,a), s = project(vertices[i].p,b);
        if (std::fabs(p.x)>1 || std::fabs(p.y)>1 || p.z<0 || p.z>1) continue;
        if (std::fabs(p.x-s.x)+std::fabs(p.y-s.y) > .001f) ++moved;
        visible_area += std::fabs((q.x-p.x)*(r.y-p.y)-(r.x-p.x)*(q.y-p.y));
    }
    check(moved>0 && visible_area>.05f, "no visible geometry affected by the controls");
}

void upload(Session& s, uint32_t id, const std::vector<gfx::Vertex>& v,
            const std::vector<gfx::Vertex>& repeat) {
    check(!v.empty() && v.size() % 3 == 0 && v.size() <= GLINK_VERTICES, "triangle list");
    size_t bytes = v.size()*sizeof(gfx::Vertex);
    check(v.size()==repeat.size() && !std::memcmp(v.data(), repeat.data(), bytes), "deterministic mesh");
    bool varying = false;
    for (const auto& x : v) {
        // The lighthouse lens has a 1.45x highlight with up to 1.03x facet tint.
        for (float c : {x.c.x, x.c.y, x.c.z})
            check(c>=0 && c<=1.5f, "color including highlight margin");
        check(x.c.w>=0 && x.c.w<=1, "alpha");
        check(x.p.w>=0 && x.p.w<=1 && x.n.w>=0 && x.n.w<=1, "texture coordinates");
        varying |= x.c.y != v.front().c.y;
    }
    check(varying, "constant material");
    s.send(GL_VERTEX, id, uint32_t(v.size()), v.data(), bytes);
    check(s.state.slots[id].count==v.size(), "stored mesh extent");
}

Packet frame(bool world, bool preview, float heading, float scroll, uint32_t count) {
    Packet result{};
    auto& p = result.pass;
    p.width=preview?1280:480;
    p.height=preview?720:270;
    p.vertex=world?6:7;
    p.texture=8;
    p.mode=world?GL_WORLD:GL_QUADS;
    p.ranges=1;
    p.params[0]=std::cos(heading);
    p.params[1]=std::sin(heading);
    p.params[2]=world?0.f:1.f;
    p.params[3]=scroll;
    p.clear[0]=.027f; p.clear[1]=.069f; p.clear[2]=.117f; p.clear[3]=1.f;
    result.range={0,count};
    return result;
}
} // namespace

int main() {
    linkgpu::Content content, repeat;
    Session session;
    session.send(GL_HELLO);
    upload(session,6,content.world,repeat.world);
    upload(session,7,content.layers,repeat.layers);
    constexpr uint32_t side = linkgpu::Content::side;
    const GLImage image{side,side};
    check(side && side<=GLINK_DIM && content.pixels.size()==side*side, "texture dimensions");
    check(content.pixels==repeat.pixels, "deterministic texture");
    check(std::all_of(content.pixels.begin(),content.pixels.end(),
                      [](uint32_t x){return (x>>24)==255;}), "texture alpha");
    auto levels=std::minmax_element(content.pixels.begin(),content.pixels.end());
    check(*levels.first!=*levels.second, "texture variation");
    std::vector<uint8_t> payload(sizeof(image)+content.pixels.size()*4);
    std::memcpy(payload.data(),&image,sizeof(image));
    std::memcpy(payload.data()+sizeof(image),content.pixels.data(),content.pixels.size()*4);
    session.send(GL_TEXTURE,8,0,payload.data(),payload.size()-1,GL_INVALID);
    session.send(GL_TEXTURE,8,0,payload.data(),payload.size());
    auto allocation=session.state.bytes;
    for (bool preview : {false,true}) for (bool world : {true,false}) {
        const auto& vertices = world ? content.world : content.layers;
        auto a=frame(world,preview,0.f,-.53f,uint32_t(vertices.size()));
        auto b=frame(world,preview,1.4f,.53f,uint32_t(vertices.size()));
        check_view(vertices,a.pass,b.pass);
        for (const auto& packet : {a,b}) {
            session.send(GL_DRAW,0,1,&packet,sizeof(packet));
            check(session.state.width==packet.pass.width && session.state.height==packet.pass.height,
                  "frame extent");
            session.send(GL_READ_COLOR);
            check(session.state.bytes==allocation,"persistent resources");
        }
        auto bad=a;
        bad.range.first=3;
        session.send(GL_DRAW,0,1,&bad,sizeof(bad),GL_INVALID);
        bad=a;
        bad.pass.params[3]=std::numeric_limits<float>::infinity();
        session.send(GL_DRAW,0,1,&bad,sizeof(bad),GL_INVALID);
    }
    session.send(GL_HIDE);
    for (unsigned id : {6u,7u,8u}) session.send(GL_RELEASE,id);
    check(!session.state.bytes,"all demo resources released");
    auto stale=frame(true,true,0,0,uint32_t(content.world.size()));
    session.send(GL_DRAW,0,1,&stale,sizeof(stale),GL_RESOURCE);
    std::printf("Demo validation passed: %zu world and %zu layer triangles, %u x %u texture\n",
                content.world.size()/3,content.layers.size()/3,side,side);
}
