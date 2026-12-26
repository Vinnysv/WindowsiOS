// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the production session and Metal renderer without a window or a VM.
// Hosts without a Metal device still compile this test, but cannot run it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "gpu_link.h"
#include "gpu_preview.h"
#include "../../tools/graphics/scene.hpp"
#include <cstring>
#include <memory>

namespace {
void check(bool good, const char *what) {
    if (!good) throw std::runtime_error(what);
}

struct Session {
    std::unique_ptr<void, decltype(&glink_close)> connection{glink_open(), glink_close};
    std::vector<uint8_t> bytes = std::vector<uint8_t>(GLINK_LIMIT);
    uint32_t sequence = 0;
    unsigned timed = 0;

    GLReply send(uint32_t op, uint32_t slot = 0, uint32_t count = 0,
                 const void *data = nullptr, uint32_t size = 0, uint32_t read = 0,
                 uint32_t flags = 0) {
        const GLRequest request{GLINK_MAGIC, GLINK_VERSION, op, ++sequence, size, slot, count, flags};
        GLReply reply{};
        glink_handle(connection.get(), &request, static_cast<const uint8_t *>(data), &reply, bytes.data());
        if (reply.status != GL_OK)
            std::fprintf(stderr, "Metal request %u, opcode %u, status %u\n", sequence, op, reply.status);
        check(reply.magic == GLINK_MAGIC && reply.version == GLINK_VERSION &&
              reply.status == GL_OK && reply.sequence == sequence, "Bad completion");
        const bool batch = op == GL_DRAW || op == GL_DISPATCH || op == GL_UPLOAD;
        check(reply.completed == (batch ? count : 1u) && reply.bytes == read, "Bad counts");
        if (batch && reply.gpu_ns) ++timed;
        return reply;
    }
};

constexpr uint32_t width = 127, height = 89, colorBytes = width * height * 4;
constexpr uint32_t middle = (height / 2 * width + width / 2) * 4;
constexpr uint32_t mesh = 3, tex = 7, states = 9;
struct Draw {
    GLPass pass;
    GLRange ranges[2];
};
static_assert(sizeof(Draw) == sizeof(GLPass) + 2 * sizeof(GLRange));

void testGraphics(Session& s) {
    // Non-aligned row pitches require staging and readback to match tightly.
    constexpr uint32_t texBytes = 11 * 7 * 4;
    struct Image { GLImage info; uint8_t rgba[texBytes]; } image{{11,7},{}};
    static_assert(sizeof(image) == sizeof(GLImage) + texBytes);
    for (size_t i = 0; i < texBytes; i += 4) {
        image.rgba[i] = 255;
        image.rgba[i+3] = 255;
    }
    s.send(GL_TEXTURE, tex, 0, &image, sizeof(image));
    s.send(GL_READ_TEXTURE, tex, 0, nullptr, 0, texBytes);
    check(!std::memcmp(s.bytes.data(), image.rgba, texBytes), "Texture allocation mismatch");

    std::vector<gfx::Vertex> square;
    gfx::Data::rect(square, -.5f, -.5f, 1.f, 1.f, {1,1,1,.5f});
    s.send(GL_VERTEX, mesh, 6, square.data(), 6 * sizeof(gfx::Vertex));
    Draw commands[2] = {
        {{GL_QUADS,width,height,mesh,tex,2,0,0,{1,0,1,0},{0,0,0,1}},{{0,3},{3,3}}},
        {{GL_QUADS,width,height,mesh,tex,2,0,0,{1,0,1,0},{0,0,0,1}},{{0,3},{3,3}}}
    };
    // First pass is translated out of the center. The second must replace it.
    commands[0].pass.params[3] = .75f;
    s.send(GL_DRAW, 0, 2, commands, sizeof(commands));
    s.send(GL_READ_COLOR, 0, 0, nullptr, 0, colorBytes);
    check(s.bytes[middle] == 0 && s.bytes[middle+1] == 0 &&
          std::abs(int(s.bytes[middle+2])-128) <= 1 && s.bytes[2] == 0,
          "Incorrect alpha, BGRA order, geometry or final pass");

    // Mutate the bound texture in a single submission. The last upload wins.
    uint8_t batch[texBytes * 2]{};
    for (size_t i = 0; i < texBytes; i += 4) {
        batch[i+2] = batch[i+3] = 255;
        batch[texBytes+i+1] = batch[texBytes+i+3] = 255;
    }
    s.send(GL_UPLOAD, tex, 2, batch, sizeof(batch));
    s.send(GL_READ_TEXTURE, tex, 0, nullptr, 0, texBytes);
    check(!std::memcmp(s.bytes.data(), batch + texBytes, texBytes), "Texture update mismatch");
    s.send(GL_DRAW, 0, 1, &commands[1], sizeof(Draw));
    s.send(GL_READ_COLOR, 0, 0, nullptr, 0, colorBytes);
    check(std::abs(int(s.bytes[middle+1])-128) <= 1 && !s.bytes[middle+2], "Stale texture");

    std::memset(image.rgba, 255, sizeof(image.rgba));
    s.send(GL_UPLOAD, tex, 1, image.rgba, texBytes);
    // Two overlapping triangles at different depths. Draw the near one first.
    std::vector<gfx::Vertex> triangles;
    for (float z : {-.24f, .24f}) {
        gfx::V4 tint = z < 0 ? gfx::V4{1,0,0,1} : gfx::V4{0,0,1,1};
        for (auto p : {gfx::V4{-.8f,-.7f,0,0},gfx::V4{.8f,-.7f,0,0},gfx::V4{0,.8f,0,0}}) {
            float y = .11f + (p.y - z * 1.01f) / 1.59f;
            triangles.push_back({{p.x/1.14f,y,z,0},{0,1,0,0},tint});
        }
    }
    s.send(GL_VERTEX, mesh, 6, triangles.data(), 6 * sizeof(gfx::Vertex));
    Draw world{{GL_WORLD,width,height,mesh,tex,2,0,0,{1,0,0,0},{0,0,0,1}},{{0,3},{3,3}}};
    GLReply first = s.send(GL_DRAW, 0, 1, &world, sizeof(world), 0, GL_SHOW);
    check(!(first.flags & GL_SHOW) && !glink_preview_enabled() && glink_preview_available(),
          "Incorrect opt-in preview state");
    glink_preview_enable(1);
    GLReply next = s.send(GL_DRAW, 0, 1, &world, sizeof(world), 0, GL_SHOW);
    uint32_t frame = 0;
    id<MTLTexture> current = glink_acquire(&frame);
    check((next.flags & GL_SHOW) && current && frame == next.sequence &&
          current.width == width && current.height == height, "Preview sequence mismatch");
    s.send(GL_READ_COLOR, 0, 0, nullptr, 0, colorBytes);
    check(!s.bytes[middle] && s.bytes[middle+2] > 150, "Depth test failed");
    s.send(GL_HIDE);
    check(!glink_preview_available() && !glink_preview_enabled(), "Preview persisted after HIDE");
    s.send(GL_RELEASE, mesh);
    s.send(GL_RELEASE, tex);
}

void testCompute(Session& s) {
    gfx::V4 values[128];
    for (unsigned round = 0; round < 2; ++round) {
        for (unsigned i = 0; i < 128; ++i)
            values[i] = {float(i)/128, float(127-i)/128, float(round)-.3f, float(i%11)/10};
        s.send(GL_STATES, states, 128, values, sizeof(values));
        s.send(GL_DISPATCH, states, 4);
        s.send(GL_READ_STATES, states, 0, nullptr, 0, sizeof(values));
        for (unsigned i = 0; i < 128; ++i) {
            gfx::V4 actual;
            std::memcpy(&actual, s.bytes.data() + sizeof(actual)*i, sizeof(actual));
            gfx::V4 ref = gfx::iterate(values[i]);
            float error = std::abs(actual.x-ref.x)+std::abs(actual.y-ref.y)
                        + std::abs(actual.z-ref.z)+std::abs(actual.w-ref.w);
            check(error < .001f, "Compute mismatch");
        }
    }
    s.send(GL_RELEASE, states);
}
} // namespace

int main() {
    @autoreleasepool {
        if (!MTLCreateSystemDefaultDevice()) {
            std::puts("SKIP GPU Link Metal runtime (no Metal device). Hardware results unavailable.");
            return 0;
        }
        try {
            Session session;
            check(session.connection != nullptr, "Cannot open test session");
            session.send(GL_HELLO);
            testGraphics(session);
            testCompute(session);
            std::printf("PASS Metal 2D, 3D, depth, uploads, preview and compute. %u completed requests, "
                        "%u GPU-timed batches.\n", session.sequence, session.timed);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Metal smoke failed: %s\n", error.what());
            return 1;
        }
    }
    return 0;
}
