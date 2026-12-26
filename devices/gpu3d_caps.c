// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu3d.h"

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) && TARGET_OS_IPHONE
extern int hv3_venus_available(Hv3 *g);
#endif

enum {
    GET_CAPSET_INFO = 0x0108, GET_CAPSET = 0x0109,
    CAP_VIRGL = 1, CAP_VIRGL2 = 2, CAP_VENUS = 4, CAP_NEPTUNE = 7
};

/* Match the pinned renderer ABI, not guessed device capabilities.
   VirGL starts its payload with max_version. Both proxy protocols use
   capset version zero but put their own wire version in the first word. */
static uint32_t wire_version(const Hv3Cap *cap) {
    switch (cap->id) {
    case CAP_VIRGL:   return cap->version == 1 && cap->bytes == 308  ? 1 : 0;
    case CAP_VIRGL2:  return cap->version == 2 && cap->bytes == 1408 ? 2 : 0;
    case CAP_VENUS:   return cap->version == 0 && cap->bytes == 160  ? 1 : 0;
    case CAP_NEPTUNE: return cap->version == 0 && cap->bytes == 60   ? 2 : 0;
    default:          return 0;
    }
}

/* get_cap_set can succeed before the renderer has initialized. fill_caps
   returns void and can leave the destination untouched. Use aligned scratch
   storage, require an actual response and never return uninitialized bytes. */
static uint32_t read_caps(Hv3 *g, const Hv3Cap *cap, uint32_t version, uint8_t *out) {
    uint32_t wire = wire_version(cap);
    if (!wire || version > cap->version || !g->api.fill_caps) return H3_PARAM;
    uint32_t *data = calloc(1, cap->bytes);
    if (!data) return H3_NOMEM;
    g->api.fill_caps(cap->id, version, data);
    int valid = data[0] == wire;
    if (valid && out) memcpy(out, data, cap->bytes);
    free(data);
    return valid ? H3_CAP : H3_ERR;
}

/* Called during initialization with the GL context current, before the
   guest has access to the adapter. The runtime has already tested a
   Neptune context. Windows also needs a usable VirGL shadow context.
   A failed optional Venus context must not disable working Direct3D. */
int hv3_discover(Hv3 *g) {
    static const uint32_t ids[] = {CAP_VIRGL, CAP_VIRGL2, CAP_VENUS, CAP_NEPTUNE};
    _Static_assert(sizeof(ids) / sizeof(ids[0]) <= H3_CAPSETS, "capset storage");
    if (!g) return -1;
    g->ncaps = 0;
    memset(g->caps, 0, sizeof g->caps);
    if (!g->api.get_cap_set || !g->api.fill_caps) return -1;
    Hv3Cap caps[H3_CAPSETS];
    uint32_t count = 0;
    int shadow = 0, neptune = 0;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        Hv3Cap cap = {.id = ids[i]};
        g->api.get_cap_set(cap.id, &cap.version, &cap.bytes);
        if (read_caps(g, &cap, cap.version, NULL) != H3_CAP) continue;
        if (cap.id == CAP_VENUS) {
            static const char name[] = "venus-probe";
            const uint32_t probe = 0x7ffffffdu;
#if defined(__APPLE__) && TARGET_OS_IPHONE
            if (!hv3_venus_available(g)) continue;
#endif
            if (!g->api.context_create_with_flags || !g->api.context_destroy ||
                g->api.context_create_with_flags(probe, cap.id, sizeof(name) - 1, name)) continue;
            g->api.context_destroy(probe);
        }
        if (cap.id == CAP_VIRGL || cap.id == CAP_VIRGL2) shadow = 1;
        if (cap.id == CAP_NEPTUNE) neptune = 1;
        caps[count++] = cap;
    }
    if (!shadow || !neptune) return -1;
    memcpy(g->caps, caps, count * sizeof *caps);
    g->ncaps = count;
    return 0;
}

H3_CMD(hv3_caps_cmd) {
    _Static_assert(sizeof(Hv3Header) == 24, "VirtIO GPU control header");
    if (!len) return H3_PARAM;
    uint32_t capacity = *len;
    *len = 0;
    uint32_t fields[2];
    if (!g || !cmd || !out || size < sizeof(Hv3Header) + sizeof fields ||
        !g->ncaps || g->ncaps > H3_CAPSETS) return H3_PARAM;
    Hv3Header hdr;
    memcpy(&hdr, cmd, sizeof hdr);
    memcpy(fields, cmd + sizeof hdr, sizeof fields);
    if (hdr.op == GET_CAPSET_INFO) {
        uint32_t info[4] = {0};
        if (capacity < sizeof info) return H3_PARAM;
        /* The standard terminator for an index beyond num_capsets is
           a zeroed capset-info response, not an alias of the last index. */
        if (fields[0] < g->ncaps) {
            const Hv3Cap *cap = &g->caps[fields[0]];
            info[0] = cap->id;
            info[1] = cap->version;
            info[2] = cap->bytes;
        }
        memcpy(out, info, sizeof info);
        *len = sizeof info;
        return H3_INFO;
    }
    if (hdr.op == GET_CAPSET) {
        for (uint32_t i = 0; i < g->ncaps; ++i) {
            const Hv3Cap *cap = &g->caps[i];
            if (cap->id != fields[0]) continue;
            if (cap->bytes > capacity) return H3_PARAM;
            uint32_t result = read_caps(g, cap, fields[1], out);
            if (result == H3_CAP) *len = cap->bytes;
            return result;
        }
    }
    return H3_PARAM;
}
