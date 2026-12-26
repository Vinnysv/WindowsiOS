// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "gpu_link.h"
typedef struct GLSlot { uint32_t kind, count, width, height, bytes; } GLSlot;
typedef struct GLState {
    GLSlot slots[GLINK_SLOTS];
    uint32_t bytes,width,height,sequence;
    uint32_t output_ready[GLINK_SLOTS];
} GLState;
// Index 0 is valid. For GL_STATES count must be a multiple of 64.
// Validation writes a complete candidate metadata copy to next on success.
// Commit it only after backend execution and verification.
#ifdef __cplusplus
extern "C" {
#endif
uint32_t glink_validate(const GLState *state,const GLRequest *req,const uint8_t *in,GLState *next);
#ifdef __cplusplus
}
#endif
