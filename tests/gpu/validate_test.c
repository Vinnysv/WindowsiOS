// SPDX-License-Identifier: GPL-2.0-or-later
// CPU-only contract checks. No Metal device or network connection required.
#include "gpu_validate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GLState state;
static unsigned checks, packets;
static uint8_t large[GLINK_LIMIT];

#define CHECK(test) do { ++checks; if (!(test)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #test); exit(1); \
} } while (0)

static GLRequest request(uint32_t op, uint32_t slot, uint32_t count, uint32_t bytes) {
    return (GLRequest){GLINK_MAGIC, GLINK_VERSION, op, state.sequence+1, bytes, slot, count, 0};
}

// Commit only successful packets. Invalid requests must leave both the current
// state and a previously populated candidate untouched, even on a late error.
static void submit(GLRequest req, const void *payload, uint32_t expected, int line) {
    GLState before = state, next, sentinel;
    memset(&sentinel, 0xa5, sizeof sentinel);
    next = sentinel;
    ++packets;
    uint32_t rc = glink_validate(&state, &req, payload, &next);
    if (rc != expected) {
        fprintf(stderr, "line %d: op=%u seq=%u bytes=%u expected=%u got=%u\n",
                line, req.op, req.sequence, req.bytes, expected, rc);
        exit(1);
    }
    CHECK(!memcmp(&before, &state, sizeof before));
    if (rc != GL_OK) {
        CHECK(!memcmp(&next, &sentinel, sizeof next));
        return;
    }
    CHECK(next.sequence == req.sequence);
    uint64_t total = 0;
    for (unsigned i=0; i<GLINK_SLOTS; ++i) total += next.slots[i].bytes;
    CHECK(total == next.bytes && total <= GLINK_BYTES);
    state = next;
}
#define SEND(req,payload,rc) submit((req),(payload),(rc),__LINE__)
#define EMPTY(op,rc) SEND(request(op,0,0,0),NULL,rc)

static void handshake(void) {
    memset(&state, 0, sizeof state);
    GLRequest h = request(GL_HELLO,0,0,0);
    GLState out;
    CHECK(glink_validate(NULL,&h,NULL,&out) == GL_INVALID);
    CHECK(glink_validate(&state,NULL,NULL,&out) == GL_INVALID);
    CHECK(glink_validate(&state,&h,NULL,NULL) == GL_INVALID);
    EMPTY(GL_HIDE,GL_INVALID);
    GLRequest bad=h; bad.version++; SEND(bad,NULL,GL_UNSUPPORTED);
    bad=h; bad.magic=0; SEND(bad,NULL,GL_INVALID);
    bad=h; bad.flags=GL_SHOW; SEND(bad,NULL,GL_INVALID);
    bad=h; bad.sequence=0; SEND(bad,NULL,GL_INVALID);
    bad=h; bad.sequence=2; SEND(bad,NULL,GL_INVALID);
    SEND(request(GL_HELLO,1,0,0),NULL,GL_INVALID);
    SEND(request(GL_HELLO,0,1,0),NULL,GL_INVALID);
    SEND(request(GL_HELLO,0,0,1),large,GL_INVALID);
    SEND(h,NULL,GL_OK);
    SEND(h,NULL,GL_INVALID);
    EMPTY(GL_HELLO,GL_INVALID);
    EMPTY(UINT32_MAX,GL_UNSUPPORTED);
    EMPTY(GL_READ_COLOR,GL_RESOURCE);
    EMPTY(GL_RELEASE,GL_RESOURCE);
    EMPTY(GL_HIDE,GL_OK);
    state.sequence=UINT32_MAX-1;
    EMPTY(GL_HIDE,GL_OK);
    EMPTY(GL_HIDE,GL_INVALID);
    memset(&state,0,sizeof state);
    EMPTY(GL_HELLO,GL_OK);
}

static void resources(void) {
    uint32_t v[6*12]={0};
    GLRequest vertex=request(GL_VERTEX,0,6,sizeof v);
    SEND(vertex,NULL,GL_INVALID);
    SEND(request(GL_VERTEX,GLINK_SLOTS,6,sizeof v),v,GL_INVALID);
    SEND(request(GL_VERTEX,UINT32_MAX,6,sizeof v),v,GL_INVALID);
    SEND(request(GL_VERTEX,0,UINT32_MAX,sizeof v),v,GL_INVALID);
    SEND(request(GL_VERTEX,0,6,sizeof v-1),v,GL_INVALID);
    SEND(request(GL_VERTEX,0,0,0),NULL,GL_INVALID);
    SEND(request(GL_VERTEX,0,GLINK_VERTICES,GLINK_LIMIT+1),large,GL_INVALID);
    const uint32_t invalid[] = {0x7fc00000,0x7f800000,0xff800000,0x49800001,0xc9800001};
    for(unsigned i=0;i<sizeof invalid/sizeof *invalid;i++){
        v[71]=invalid[i];
        SEND(vertex,v,GL_INVALID);
    }
    v[71]=0xc9800000;
    uint8_t unaligned[sizeof v+1];
    memcpy(unaligned+1,v,sizeof v);
    SEND(vertex,unaligned+1,GL_OK);
    CHECK(state.slots[0].count==6 && state.bytes==sizeof v);
    SEND(request(GL_VERTEX,0,3,sizeof v/2),v,GL_OK);
    CHECK(state.slots[0].count==3 && state.bytes==sizeof v/2);
    SEND(request(GL_VERTEX,0,6,sizeof v),v,GL_OK);

    struct { GLImage header; uint32_t pixels[6]; } image={{3,2},{UINT32_MAX}};
    GLRequest texture=request(GL_TEXTURE,1,0,sizeof image);
    SEND(request(GL_TEXTURE,0,0,sizeof image),&image,GL_RESOURCE);
    SEND(request(GL_TEXTURE,1,0,7),&image,GL_INVALID);
    SEND(request(GL_TEXTURE,1,1,sizeof image),&image,GL_INVALID);
    SEND(request(GL_TEXTURE,1,0,sizeof image-1),&image,GL_INVALID);
    image.header.width=UINT32_MAX; SEND(texture,&image,GL_INVALID);
    image.header.width=0; SEND(texture,&image,GL_INVALID);
    image.header.width=3; SEND(texture,&image,GL_OK);
    CHECK(state.slots[1].width==3 && state.slots[1].height==2 && state.slots[1].bytes==24);
    SEND(request(GL_READ_TEXTURE,1,0,0),NULL,GL_OK);
    SEND(request(GL_READ_TEXTURE,0,0,0),NULL,GL_RESOURCE);
    SEND(request(GL_UPLOAD,1,0,0),NULL,GL_INVALID);
    SEND(request(GL_UPLOAD,1,5,120),large,GL_INVALID);
    SEND(request(GL_UPLOAD,1,4,95),large,GL_INVALID);
    SEND(request(GL_UPLOAD,1,4,96),large,GL_OK);

    unsigned slot=GLINK_SLOTS-1;
    uint32_t input[64*4]={0};
    SEND(request(GL_STATES,slot,63,sizeof input-16),input,GL_INVALID);
    SEND(request(GL_STATES,slot,GLINK_THREADS+64,sizeof input),input,GL_INVALID);
    input[177]=0x7fc00000;
    SEND(request(GL_STATES,slot,64,sizeof input),input,GL_INVALID);
    input[177]=0;
    SEND(request(GL_STATES,slot,64,sizeof input),input,GL_OK);
    CHECK(state.slots[slot].bytes==sizeof input*2);
    SEND(request(GL_READ_STATES,slot,0,0),NULL,GL_RESOURCE);
    SEND(request(GL_DISPATCH,1,1,0),NULL,GL_RESOURCE);
    SEND(request(GL_DISPATCH,slot,0,0),NULL,GL_INVALID);
    SEND(request(GL_DISPATCH,slot,5,0),NULL,GL_INVALID);
    SEND(request(GL_DISPATCH,slot,4,0),NULL,GL_OK);
    SEND(request(GL_READ_STATES,slot,0,0),NULL,GL_OK);
    SEND(request(GL_STATES,slot,64,sizeof input),input,GL_OK);
    SEND(request(GL_READ_STATES,slot,0,0),NULL,GL_RESOURCE);
    SEND(request(GL_RELEASE,slot,0,0),NULL,GL_OK);
    SEND(request(GL_RELEASE,slot,0,0),NULL,GL_RESOURCE);
    SEND(request(GL_VERTEX,slot,6,sizeof v),v,GL_OK);
}

typedef struct { GLPass p; GLRange range[2]; } Frame;
static void draws(void) {
    Frame frames[GLINK_FRAMES]={0};
    for(unsigned i=0;i<GLINK_FRAMES;i++){
        frames[i].p=(GLPass){.mode=GL_WORLD,.width=640,.height=360,.vertex=0,.texture=1,.ranges=2};
        frames[i].range[0]=(GLRange){0,3};
        frames[i].range[1]=(GLRange){3,3};
    }
    frames[0].p.mode=GL_QUADS;
    frames[0].p.params[2]=1;
    GLRequest batch=request(GL_DRAW,0,GLINK_FRAMES,sizeof frames);
    batch.flags=GL_SHOW;
    // Every possible truncation, including complete frames in a short batch.
    for(unsigned i=0;i<sizeof frames;i++) {
        GLRequest cut=batch; cut.bytes=i;
        SEND(cut,frames,GL_INVALID);
    }
    GLRequest bad=batch; bad.flags=2; SEND(bad,frames,GL_INVALID);
    bad=batch; bad.slot=1; SEND(bad,frames,GL_INVALID);
    bad=batch; bad.count--; SEND(bad,frames,GL_INVALID);
    bad=batch; bad.count++; SEND(bad,frames,GL_INVALID);
    bad=batch; bad.count=0; SEND(bad,frames,GL_INVALID);
#define REJECT(field,value,rc) do { Frame saved=frames[3]; frames[3].field=(value); \
    SEND(batch,frames,rc); frames[3]=saved; } while(0)
    REJECT(p.mode,0,GL_UNSUPPORTED);
    REJECT(p.params[2],1,GL_INVALID);
    REJECT(p.clear[3],1048577,GL_INVALID);
    REJECT(p.pad0,1,GL_INVALID);
    REJECT(p.pad1,1,GL_INVALID);
    REJECT(p.width,0,GL_INVALID);
    REJECT(p.width,639,GL_INVALID);
    REJECT(p.height,GLINK_DIM+1,GL_INVALID);
    REJECT(p.texture,GLINK_SLOTS,GL_INVALID);
    REJECT(p.vertex,1,GL_RESOURCE);
    REJECT(p.texture,0,GL_RESOURCE);
    REJECT(p.ranges,0,GL_INVALID);
    REJECT(p.ranges,UINT32_MAX,GL_INVALID);
    REJECT(range[1].count,0,GL_INVALID);
    REJECT(range[1].count,1,GL_INVALID);
    REJECT(range[1].count,6,GL_INVALID);
    REJECT(range[1].first,4,GL_INVALID);
    REJECT(range[1].first,UINT32_MAX,GL_INVALID);
#undef REJECT
    uint8_t unaligned[sizeof frames+1];
    memcpy(unaligned+1,frames,sizeof frames);
    SEND(batch,unaligned+1,GL_OK);
    CHECK(state.width==640 && state.height==360);
    EMPTY(GL_READ_COLOR,GL_OK);
    EMPTY(GL_HIDE,GL_OK);
    frames[0].p.params[2]=2;
    frames[0].p.width=GLINK_DIM; frames[0].p.height=GLINK_DIM/2;
    SEND(request(GL_DRAW,0,1,sizeof(Frame)),frames,GL_OK);
    EMPTY(GL_READ_COLOR,GL_OK);
    frames[0].p.height++;
    SEND(request(GL_DRAW,0,1,sizeof(Frame)),frames,GL_OK);
    EMPTY(GL_READ_COLOR,GL_RESOURCE);

    struct { GLPass p; GLRange ranges[GLINK_DRAWS+1]; } many={0};
    many.p=frames[1].p;
    many.p.ranges=GLINK_DRAWS;
    for(unsigned i=0;i<=GLINK_DRAWS;i++)many.ranges[i]=(GLRange){0,3};
    SEND(request(GL_DRAW,0,1,sizeof many-sizeof(GLRange)),&many,GL_OK);
    many.p.ranges++;
    SEND(request(GL_DRAW,0,1,sizeof many),&many,GL_INVALID);
    unsigned n=GLINK_VERTICES/6*3;
    SEND(request(GL_VERTEX,0,n,48*n),large,GL_OK);
    frames[0].range[0]=(GLRange){0,n};
    frames[0].range[1]=(GLRange){0,n};
    SEND(request(GL_DRAW,0,1,sizeof(Frame)),frames,GL_OK);
    many.p.ranges=3;
    many.ranges[0]=many.ranges[1]=(GLRange){0,n};
    many.ranges[2]=(GLRange){0,6};
    SEND(request(GL_DRAW,0,1,sizeof(GLPass)+3*sizeof(GLRange)),&many,GL_INVALID);
    SEND(request(GL_RELEASE,1,0,0),NULL,GL_OK);
    SEND(request(GL_DRAW,0,1,sizeof(Frame)),frames,GL_RESOURCE);
}

static void budgets(void) {
    memset(&state,0,sizeof state);
    EMPTY(GL_HELLO,GL_OK);
    for(unsigned i=0;i<8;i++)
        SEND(request(GL_STATES,i,GLINK_THREADS,GLINK_THREADS*16),large,GL_OK);
    CHECK(state.bytes==GLINK_BYTES);
    SEND(request(GL_STATES,8,64,1024),large,GL_RESOURCE);
    SEND(request(GL_STATES,7,GLINK_THREADS,GLINK_THREADS*16),large,GL_OK);
    SEND(request(GL_RELEASE,7,0,0),NULL,GL_OK);
    CHECK(state.bytes==GLINK_BYTES-GLINK_LIMIT);
    GLImage image={1024,512}; memcpy(large,&image,sizeof image);
    SEND(request(GL_TEXTURE,8,0,sizeof image+GLINK_LIMIT/4),large,GL_OK);
    SEND(request(GL_UPLOAD,8,4,GLINK_LIMIT),large,GL_OK);
    SEND(request(GL_UPLOAD,8,4,GLINK_LIMIT+1),large,GL_INVALID);
}

int main(void) {
    handshake();
    resources();
    draws();
    budgets();
    printf("GPU protocol validation: %u packets, %u checks passed\n", packets, checks);
    return 0;
}
