// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "link_client.hpp"
#include "scene.hpp"
#include "../../host/gpu_link.h"
#include <cstring>

namespace linkgpu {

// Slot assignments belong to this client, not the rendering protocol. Upload
// tests update a different texture so they cannot corrupt following draws.
enum : uint32_t { ScrollSlot, CitySlot, FillSlot, TextureSlot, StatesSlot, UploadSlot };

template<class Transport> class SceneBatch {
    Transport& client;
    std::vector<uint8_t> packet;
    std::vector<uint8_t> staging;
    std::array<GLRange, gfx::towers> buildings{};

    void vertices(uint32_t slot, const std::vector<gfx::Vertex>& mesh) {
        client.send(GL_VERTEX, slot, static_cast<uint32_t>(mesh.size()), 0,
                    mesh.data(), mesh.size()*sizeof(gfx::Vertex));
    }
    void append(const GLPass& pass, const GLRange* ranges) {
        if (!ranges || !pass.ranges || pass.ranges > GLINK_DRAWS)
            throw std::invalid_argument("Invalid draw ranges");
        const size_t pos=packet.size(), bytes=pass.ranges*sizeof(*ranges);
        packet.resize(pos+sizeof(pass)+bytes);
        std::memcpy(packet.data()+pos, &pass, sizeof(pass));
        std::memcpy(packet.data()+pos+sizeof(pass), ranges, bytes);
    }
    GLReply flush(unsigned count, bool show) {
        return client.send(GL_DRAW, 0, count, show ? GL_SHOW : 0,
                           packet.data(), packet.size());
    }

public:
    gfx::Data data;

    explicit SceneBatch(Transport& c) : client(c) {
        static_assert(sizeof(gfx::V4)==16 && sizeof(unsigned)==4);
        static_assert(gfx::towers<=GLINK_DRAWS && gfx::batch<=GLINK_FRAMES);
        static_assert(gfx::side*gfx::side*4*GLINK_FRAMES<=GLINK_LIMIT);
        packet.reserve(GLINK_FRAMES*(sizeof(GLPass)+GLINK_DRAWS*sizeof(GLRange)));
        vertices(ScrollSlot, data.scroll);
        vertices(CitySlot, data.city);
        vertices(FillSlot, data.fill);
        const auto stride=static_cast<uint32_t>(data.city.size()/gfx::towers);
        if (stride*gfx::towers != data.city.size() || stride%3)
            throw std::logic_error("City cannot be divided into triangle ranges");
        for (uint32_t i=0; i<gfx::towers; ++i) buildings[i]={i*stride, stride};

        const GLImage image{gfx::side,gfx::side};
        const size_t bytes=data.pixels.size()*sizeof(unsigned);
        staging.resize(GLINK_FRAMES*bytes);
        std::memcpy(staging.data(), &image, sizeof(image));
        std::memcpy(staging.data()+sizeof(image), data.pixels.data(), bytes);
        for (auto id : {TextureSlot,UploadSlot})
            client.send(GL_TEXTURE, id, 0, 0, staging.data(), sizeof(image)+bytes);
        client.send(GL_STATES, StatesSlot, static_cast<uint32_t>(data.states.size()),
                    0, data.states.data(), data.states.size()*sizeof(gfx::V4));
    }

    GLReply draw(const GLPass& pass, const GLRange* ranges, bool show=false) {
        packet.clear();
        append(pass,ranges);
        return flush(1,show);
    }

    GLReply submit(gfx::Job j, unsigned frame, unsigned count, bool show=false) {
        if (static_cast<unsigned>(j)>=gfx::Count || !count || count>GLINK_FRAMES ||
            (show && (j==gfx::Compute || j==gfx::Upload)))
            throw std::invalid_argument("Invalid command batch");
        if (j==gfx::Compute) return client.send(GL_DISPATCH, StatesSlot, count);
        if (j==gfx::Upload) {
            const size_t bytes=gfx::side*gfx::side*4;
            if (data.pixels.size()!=bytes/4) throw std::logic_error("Invalid image size");
            // Every operation transfers a complete image, even inside a
            // four-operation batch. Never benchmark resending a handle.
            for (unsigned i=0; i<count; ++i)
                std::memcpy(staging.data()+i*bytes, data.pixels.data(), bytes);
            return client.send(GL_UPLOAD, UploadSlot, count, 0, staging.data(), count*bytes);
        }
        const bool world=j==gfx::City || j==gfx::HD || j==gfx::Calls;
        const uint32_t vertex=world ? CitySlot : j==gfx::Scroll ? ScrollSlot : FillSlot;
        const auto& mesh=world ? data.city : j==gfx::Scroll ? data.scroll : data.fill;
        const GLRange all{0, static_cast<uint32_t>(mesh.size())};
        const auto& scene=gfx::scenes[j];
        GLPass pass{world ? uint32_t(GL_WORLD) : uint32_t(GL_QUADS), scene.width, scene.height,
                    vertex, TextureSlot, j==gfx::Calls ? gfx::towers : 1u, 0, 0,
                    {}, {.035f,.064f,.115f,1.f}};
        packet.clear();
        for (unsigned i=0; i<count; ++i) {
            const gfx::V4 t=gfx::params(j, frame+i);
            std::memcpy(pass.params, &t, sizeof(t));
            append(pass, j==gfx::Calls ? buildings.data() : &all);
        }
        return flush(count,show);
    }

    std::vector<uint8_t> read(gfx::Job j) {
        if (static_cast<unsigned>(j)>=gfx::Count) throw std::invalid_argument("Invalid readback");
        if (j==gfx::Compute) return client.read(GL_READ_STATES, StatesSlot);
        if (j==gfx::Upload) return client.read(GL_READ_TEXTURE, UploadSlot);
        return client.read(GL_READ_COLOR);
    }
};

using Scenes=SceneBatch<Client>;

} // namespace linkgpu
