// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "link_scene.hpp"
#include <cstring>

namespace linkgpu {
namespace measurement {

// Sequence and packet validation live in Client. A successful frame must
// also acknowledge every submitted operation, even during the warmup.
inline void acknowledged(const GLReply& a, unsigned count) {
    if (a.magic != GLINK_MAGIC || a.version != GLINK_VERSION || !a.sequence ||
        a.status != GL_OK || a.bytes || a.completed != count)
        throw std::runtime_error("Metal completion mismatch");
}

struct Totals {
    uint64_t batches=0, completed=0, gpuCount=0, hostCount=0;
    double gpuNs=0, hostNs=0, wallNs=0;
    void add(const GLReply& a, double seconds) {
        ++batches;
        completed+=a.completed;
        wallNs+=seconds*1e9;
        if (a.gpu_ns) { ++gpuCount; gpuNs+=a.gpu_ns; }
        if (a.host_ns) { ++hostCount; hostNs+=a.host_ns; }
    }
    void report(gfx::Report& r, const std::string& key) const {
        if (!batches || completed != batches*gfx::batch || wallNs<=0)
            throw std::runtime_error("Incomplete Metal throughput sample");
        r.num(key+"_batches",batches,"count");
        r.num(key+"_completed",completed,"count");
        r.num(key+"_wall_ns",wallNs,"ns");
        r.num(key+"_gpu_batches",gpuCount,"count");
        r.num(key+"_host_batches",hostCount,"count");
        // The host clock and guest clock need not share an epoch. Report
        // independent durations, never subtract timestamps across domains.
        if (gpuCount==batches) r.num(key+"_gpu_ns",gpuNs,"ns");
        if (hostCount==batches) r.num(key+"_host_ns",hostNs,"ns");
    }
};

inline void validate(const gfx::Data& data, gfx::Job job, const std::vector<uint8_t>& bytes) {
    if (job==gfx::Compute) {
        if (bytes.size()!=gfx::cells*sizeof(gfx::V4) || data.states.size()!=gfx::cells)
            throw std::runtime_error("Compute readback length mismatch");
        for (unsigned i=0;i<gfx::cells;i+=181) {
            gfx::V4 actual;
            std::memcpy(&actual,bytes.data()+i*sizeof(actual),sizeof(actual));
            auto expected=gfx::iterate(data.states[i]);
            float err=std::fabs(actual.x-expected.x)+std::fabs(actual.y-expected.y)+
                      std::fabs(actual.z-expected.z)+std::fabs(actual.w-expected.w);
            if (!(err<.001f)) throw std::runtime_error("Metal compute result mismatch");
        }
        return;
    }
    const auto& scene=gfx::scenes[job];
    auto count=size_t(scene.width)*scene.height;
    if (bytes.size()!=count*4) throw std::runtime_error("Image readback length mismatch");
    if (job==gfx::Upload) {
        if (data.pixels.size()!=count || std::memcmp(bytes.data(),data.pixels.data(),bytes.size()))
            throw std::runtime_error("Metal texture upload mismatch");
        return;
    }
    unsigned changed=0;
    for (size_t i=1;i<count;i+=43)
        changed+=std::memcmp(bytes.data(),bytes.data()+4*i,3)!=0;
    if (changed<=8) throw std::runtime_error("Blank Metal frame");
}

// A new transform must produce a different image. Submit the same transform
// both as one draw and as 576 ranges, and require identical BGRA samples.
inline void verify_city(Scenes& s) {
    acknowledged(s.submit(gfx::City,0,1,false),1);
    auto first=s.read(gfx::City);
    validate(s.data,gfx::City,first);
    acknowledged(s.submit(gfx::City,83,1,false),1);
    auto rotated=s.read(gfx::City);
    validate(s.data,gfx::City,rotated);
    unsigned changed=0;
    for (size_t i=0;i<rotated.size();i+=4*43)
        changed+=std::memcmp(first.data()+i,rotated.data()+i,3)!=0;
    if (changed<32) throw std::runtime_error("Unchanged Metal scene after rotation");
    acknowledged(s.submit(gfx::Calls,83,1,false),1);
    if (rotated!=s.read(gfx::Calls))
        throw std::runtime_error("Single and multiple Metal draws disagree");
}
} // namespace measurement

// Same two passes and fences as the D3D11 and native Metal controls. Guest
// wall time includes serialization, transport, submission and completion.
// No presentation, per-frame UI work or result readback in the timed region.
template<class Pump>
void benchmark(Scenes& scenes,gfx::Report& r,Pump pump) {
    struct EndPass {
        gfx::Report& report;
        ~EndPass(){ report.pass=0; }
    } end{r};
    r.pass=0;
    pump("Verifying Metal draws and transforms");
    measurement::verify_city(scenes);
    r.num("city_validation",1,"count");
    for (int pass=1;pass<=2;pass++) {
        r.pass=pass;
        r.summary.clear();
        for (int i=0;i<gfx::Count;i++) {
            auto job=gfx::Job(i);
            const auto& scene=gfx::scenes[job];
            auto message=std::string("Metal  /  ")+std::to_string(pass)+" of 2  /  "+scene.label;
            pump(message.c_str());
            // The upload target is initially populated with the same atlas
            // as the drawing texture. Vary a pixel on every pass so a stale
            // texture cannot pass validation. No drawing resources change.
            struct Marker {
                unsigned& word;
                unsigned saved;
                ~Marker(){ word=saved; }
            } marker{scenes.data.pixels.at(0),scenes.data.pixels.at(0)};
            if (job==gfx::Upload) marker.word^=unsigned(pass);
            measurement::Totals totals;
            gfx::measure(r,job,[&](unsigned frame,unsigned count){
                double start=gfx::now();
                auto reply=scenes.submit(job,frame,count,false);
                double dt=gfx::now()-start;
                measurement::acknowledged(reply,count);
                if (count==gfx::batch) totals.add(reply,dt);
            });
            std::string key=scene.key;
            totals.report(r,key);
            measurement::validate(scenes.data,job,scenes.read(job));
            r.num(key+"_validated",1,"count");
        }
    }
}
} // namespace linkgpu
