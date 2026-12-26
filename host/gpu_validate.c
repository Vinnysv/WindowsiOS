// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu_validate.h"
#include <assert.h>
#include <string.h>

static_assert(sizeof(GLRequest) == 32 && sizeof(GLReply) == 48, "GPU envelope");
static_assert(sizeof(GLPass) == 64 && sizeof(GLRange) == 8 && sizeof(GLImage) == 8, "GPU records");
static_assert(sizeof(float) == 4, "GPU wire format requires binary32");

/* All scalars are IEEE-754 little-endian. Check the bits, including when
   compiled with finite-math optimizations. The magnitude bound (2^20)
   keeps intermediate products in the fixed shaders well within range.
   Input records need no alignment. Texture bytes are never interpreted
   as floats. */
static int valid_scalars(const void *bytes, size_t count) {
    const uint8_t *p = (const uint8_t *)bytes;
    for (size_t i = 0; i < count; ++i) {
        uint32_t bits;
        memcpy(&bits, p + i * sizeof(bits), sizeof(bits));
        if ((bits & 0x7fffffffu) > 0x49800000u) return 0;
    }
    return 1;
}

static int valid_extent(uint32_t width, uint32_t height) {
    return width && height && width <= GLINK_DIM && height <= GLINK_DIM;
}

static uint32_t validate_draw(const GLRequest *req, const uint8_t *in, GLState *candidate) {
    if (req->slot || !req->count || req->count > GLINK_FRAMES || (req->flags & ~GL_SHOW))
        return GL_INVALID;
    size_t left = req->bytes;
    for (uint32_t i = 0; i < req->count; ++i) {
        GLPass pass;
        if (left < sizeof(pass)) return GL_INVALID;
        memcpy(&pass, in, sizeof(pass));
        in += sizeof(pass);
        left -= sizeof(pass);
        if (pass.pad0 || pass.pad1 || !valid_extent(pass.width, pass.height) ||
            pass.vertex >= GLINK_SLOTS || pass.texture >= GLINK_SLOTS ||
            !pass.ranges || pass.ranges > GLINK_DRAWS || pass.ranges > left / sizeof(GLRange) ||
            !valid_scalars(pass.params, 4) || !valid_scalars(pass.clear, 4)) return GL_INVALID;
        if (pass.mode != GL_WORLD && pass.mode != GL_QUADS) return GL_UNSUPPORTED;
        if (pass.mode == GL_WORLD ? pass.params[2] != 0.0f
                                 : (pass.params[2] != 1.0f && pass.params[2] != 2.0f)) return GL_INVALID;
        if (i && (pass.width != candidate->width || pass.height != candidate->height)) return GL_INVALID;
        candidate->width = pass.width;
        candidate->height = pass.height;
        const GLSlot *v = &candidate->slots[pass.vertex];
        if (v->kind != GL_VERTEX || candidate->slots[pass.texture].kind != GL_TEXTURE) return GL_RESOURCE;

        uint32_t remaining = GLINK_VERTICES;
        for (uint32_t r = 0; r < pass.ranges; ++r) {
            GLRange range;
            memcpy(&range, in, sizeof(range));
            in += sizeof(range);
            left -= sizeof(range);
            if (!range.count || range.count % 3 || range.count > remaining ||
                range.first > v->count || range.count > v->count - range.first) return GL_INVALID;
            remaining -= range.count;
        }
    }
    return left ? GL_INVALID : GL_OK;
}

uint32_t glink_validate(const GLState *state, const GLRequest *req, const uint8_t *in, GLState *next) {
    if (!state || !req || !next || req->magic != GLINK_MAGIC || req->bytes > GLINK_LIMIT ||
        (req->bytes && !in) || req->slot >= GLINK_SLOTS || (req->op != GL_DRAW && req->flags) ||
        !req->sequence || req->sequence != state->sequence + 1u ||
        ((state->sequence == 0) != (req->op == GL_HELLO))) return GL_INVALID;
    if (req->version != GLINK_VERSION) return GL_UNSUPPORTED;
    GLState candidate = *state;
    GLSlot *slot = &candidate.slots[req->slot];
    switch (req->op) {
    case GL_HELLO:
    case GL_HIDE:
        if (req->bytes || req->count || req->slot) return GL_INVALID;
        break;
    case GL_VERTEX:
    case GL_STATES:
    case GL_TEXTURE: {
        GLSlot replacement = {0, 0, 0, 0, 0};
        replacement.kind = req->op;
        replacement.count = req->count;
        if (slot->kind && slot->kind != req->op) return GL_RESOURCE;
        if (req->op == GL_TEXTURE) {
            GLImage image;
            if (req->count || req->bytes < sizeof(image)) return GL_INVALID;
            memcpy(&image, in, sizeof(image));
            if (!valid_extent(image.width, image.height)) return GL_INVALID;
            uint64_t bytes = (uint64_t)image.width * image.height * 4;
            if (bytes + sizeof(image) != req->bytes) return GL_INVALID;
            replacement.width = image.width;
            replacement.height = image.height;
            replacement.bytes = (uint32_t)bytes;
        } else {
            int compute = req->op == GL_STATES;
            if (!req->count || req->count > (compute ? GLINK_THREADS : GLINK_VERTICES) ||
                (compute && (req->count % 64)) ||
                req->bytes != (uint64_t)req->count * (compute ? 16u : 48u) ||
                !valid_scalars(in, req->bytes / sizeof(float))) return GL_INVALID;
            replacement.bytes = compute ? 2 * req->bytes : req->bytes;
        }
        if (slot->bytes > candidate.bytes || candidate.bytes - slot->bytes > GLINK_BYTES - replacement.bytes)
            return GL_RESOURCE;
        candidate.bytes = candidate.bytes - slot->bytes + replacement.bytes;
        *slot = replacement;
        candidate.output_ready[req->slot] = 0;
        break;
    }
    case GL_DRAW: {
        uint32_t result = validate_draw(req, in, &candidate);
        if (result != GL_OK) return result;
        break;
    }
    case GL_DISPATCH:
        if (req->bytes || !req->count || req->count > GLINK_FRAMES) return GL_INVALID;
        if (slot->kind != GL_STATES) return GL_RESOURCE;
        candidate.output_ready[req->slot] = 1;
        break;
    case GL_UPLOAD:
        if (slot->kind != GL_TEXTURE) return GL_RESOURCE;
        if (!req->count || req->count > GLINK_FRAMES ||
            (uint64_t)slot->bytes * req->count != req->bytes) return GL_INVALID;
        break;
    case GL_READ_COLOR:
        if (req->bytes || req->count || req->slot) return GL_INVALID;
        if (!valid_extent(state->width, state->height) ||
            (uint64_t)state->width * state->height * 4 > GLINK_LIMIT) return GL_RESOURCE;
        break;
    case GL_READ_STATES:
        if (req->bytes || req->count) return GL_INVALID;
        if (slot->kind != GL_STATES || !candidate.output_ready[req->slot] ||
            (uint64_t)slot->count * 16 > GLINK_LIMIT) return GL_RESOURCE;
        break;
    case GL_READ_TEXTURE:
        if (req->bytes || req->count) return GL_INVALID;
        if (slot->kind != GL_TEXTURE || slot->bytes > GLINK_LIMIT) return GL_RESOURCE;
        break;
    case GL_RELEASE:
        if (req->bytes || req->count) return GL_INVALID;
        if (!slot->kind || slot->bytes > candidate.bytes) return GL_RESOURCE;
        candidate.bytes -= slot->bytes;
        memset(slot, 0, sizeof(*slot));
        candidate.output_ready[req->slot] = 0;
        break;
    default:
        return GL_UNSUPPORTED;
    }
    candidate.sequence = req->sequence;
    *next = candidate;
    return GL_OK;
}
