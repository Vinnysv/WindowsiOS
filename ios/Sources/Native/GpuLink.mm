// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#include "gpu_link.h"
#include "gpu_preview.h"
#include "gpu_validate.h"
#include "GpuRenderer.hpp"

#include <chrono>
#include <memory>
#include <new>

namespace {
using Clock = std::chrono::steady_clock;

// A single transport worker owns this state for the lifetime of a connection.
// Do not share GPU objects or resource names across clients.
struct GpuSession {
    GLState state{};
    std::unique_ptr<GLRenderer> renderer;
    bool failed = false;
};

// Derive the response length from the validated resource description, never
// from a client-supplied byte count or an unverified GPU completion.
static uint64_t resultBytes(const GLRequest& request, const GLState& state) {
    switch (request.op) {
        case GL_READ_COLOR:
            return uint64_t(state.width) * state.height * 4;
        case GL_READ_TEXTURE: {
            const auto& slot = state.slots[request.slot];
            return uint64_t(slot.width) * slot.height * 4;
        }
        case GL_READ_STATES:
            return uint64_t(state.slots[request.slot].count) * 16;
        default:
            return 0;
    }
}

static uint32_t handle(GpuSession& session, const GLRequest& request,
                       const uint8_t *input, GLReply& reply, uint8_t *output) {
    if (session.failed) return GL_FAILED;
    if (request.bytes > GLINK_LIMIT || (request.bytes && !input)) return GL_INVALID;
    GLState next{};
    uint32_t status = glink_validate(&session.state, &request, input, &next);
    if (status != GL_OK) return status;
    const uint64_t bytes = resultBytes(request, next);
    if (bytes > GLINK_LIMIT || (bytes && !output)) return GL_INVALID;

    // A failed Metal command may have updated part of a texture or buffer.
    // Such a session cannot be used again, even by retrying the sequence.
    session.failed = true;
    GLReply result = reply;
    if (request.op == GL_HELLO) {
        if (session.renderer) return GL_INVALID;
        session.renderer = std::make_unique<GLRenderer>();
        result.completed = 1;
    } else if (!session.renderer) {
        return GL_INVALID;
    } else if (request.op == GL_HIDE) {
        glink_clear_preview();
        result.completed = 1;
    } else {
        status = session.renderer->execute(&request, input, &result, output);
        if (status != GL_OK) return status;
    }
    const bool batch = request.op == GL_DRAW || request.op == GL_DISPATCH || request.op == GL_UPLOAD;
    if (result.completed != (batch ? request.count : 1u) || result.bytes != bytes)
        return GL_FAILED;
    session.state = next;
    session.failed = false;
    reply.bytes = result.bytes;
    reply.completed = result.completed;
    reply.flags = result.flags & request.flags & GL_SHOW;
    reply.gpu_ns = result.gpu_ns;
    return GL_OK;
}
} // namespace

extern "C" void *glink_open(void) {
    @autoreleasepool {
        // Delay pipeline compilation until a valid HELLO.
        return new (std::nothrow) GpuSession();
    }
}

extern "C" void glink_handle(void *opaque, const GLRequest *req, const uint8_t *input,
                            GLReply *reply, uint8_t *output) {
    @autoreleasepool {
        if (!reply) return;
        const auto start = Clock::now();
        *reply = {};
        reply->magic = GLINK_MAGIC;
        reply->version = GLINK_VERSION;
        reply->sequence = req ? req->sequence : 0;
        reply->status = GL_INVALID;
        auto *session = static_cast<GpuSession *>(opaque);
        if (!req || !session) return;

        // Never unwind through the C transport. Error responses have no
        // payload, including when a backend wrote an incomplete readback.
        @try {
            try {
                reply->status = handle(*session, *req, input, *reply, output);
            } catch (const std::bad_alloc&) {
                reply->status = GL_RESOURCE;
            } catch (...) {
                reply->status = GL_FAILED;
            }
        } @catch (NSException *exception) {
            (void)exception;
            reply->status = GL_FAILED;
        }
        if (session->failed) glink_clear_preview();
        reply->host_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - start).count();
    }
}

extern "C" void glink_close(void *opaque) {
    @autoreleasepool {
        if (!opaque) return;
        glink_clear_preview();
        delete static_cast<GpuSession *>(opaque);
    }
}
