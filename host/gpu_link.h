// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
// Version 1 is little-endian. All payloads are copied before parsing.
// A connection owns its resources. No process pointers cross this boundary.
#define GLINK_ADDR "10.0.2.5"
#define GLINK_PORT 8042
enum { GLINK_MAGIC=0x314D5648, GLINK_VERSION=1, GLINK_LIMIT=8*1024*1024,
       GLINK_SLOTS=32, GLINK_BYTES=64*1024*1024, GLINK_DIM=2048,
       GLINK_FRAMES=4, GLINK_DRAWS=1024, GLINK_THREADS=262144, GLINK_VERTICES=262144 };
enum { GL_HELLO=1, GL_VERTEX, GL_TEXTURE, GL_STATES, GL_DRAW, GL_DISPATCH,
       GL_UPLOAD, GL_READ_COLOR, GL_READ_STATES, GL_READ_TEXTURE, GL_RELEASE, GL_HIDE };
enum { GL_OK=0, GL_INVALID, GL_UNSUPPORTED, GL_RESOURCE, GL_FAILED, GL_INACTIVE };
enum { GL_SHOW=1, GL_QUADS=1, GL_WORLD=2 };
typedef struct GLRequest {
    uint32_t magic,version,op,sequence;
    uint32_t bytes,slot,count,flags;
} GLRequest;
typedef struct GLReply {
    uint32_t magic,version,status,sequence;
    uint32_t bytes,completed,flags,reserved;
    uint64_t gpu_ns,host_ns;
} GLReply;
// HELLO returns no data. VERTEX stores count vertices (3 float4, 48B each).
// STATES stores count float4. TEXTURE uses GLImage then width*height*4 RGBA8.
// DRAW: count passes, each followed by ranges GLRange entries. GL_SHOW opts
// into host preview of the last frame. All passes must have identical sizes.
// DISPATCH: slot=input AND output pair, count repeated dispatches of all states.
// UPLOAD: slot=existing texture, count consecutive full RGBA images, no header.
// READ_COLOR: last completed frame as tightly packed BGRA8. READ_TEXTURE: RGBA8.
// READ_STATES: all output float4s. RELEASE drops slot. HIDE clears preview.
// HELLO, resource, readback, RELEASE, HIDE return completed=1 on success.
// All unused request fields zero. Sequence starts at 1, HELLO is mandatory.
typedef struct GLImage { uint32_t width,height; } GLImage;
typedef struct GLPass {
    uint32_t mode,width,height,vertex,texture,ranges,pad0,pad1;
    float params[4],clear[4];
} GLPass;
typedef struct GLRange { uint32_t first,count; } GLRange;
#ifdef __cplusplus
static_assert(sizeof(GLRequest)==32 && sizeof(GLReply)==48 && sizeof(GLPass)==64 && sizeof(GLRange)==8);
extern "C" {
#endif
// One serialized client. The transport supplies validated envelope lengths,
// a GLINK_LIMIT output buffer, and a preinitialized reply. Session parses
// and validates all commands. Host service calls no UIKit on the network thread.
void *glink_open(void);
void glink_handle(void *session,const GLRequest *req,const uint8_t *in,GLReply *reply,uint8_t *out);
void glink_close(void *session);
int glink_start(const char *path);
void glink_set_active(int active);
void glink_reset(void);
void glink_stop(void);
#ifdef __cplusplus
}
#endif
