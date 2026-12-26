// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#include "gpu3d.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ANGLE supplies the external EGL display for virgl's shadow contexts.
   The firmware path must remain usable when the optional frameworks are
   absent. Resolve only bundled binaries and request Metal explicitly. */
enum {
    H3_EGL_NONE = 0x3038, H3_EGL_EXTENSIONS = 0x3055,
    H3_EGL_SURFACE_TYPE = 0x3033, H3_EGL_PBUFFER_BIT = 1,
    H3_EGL_RENDERABLE_TYPE = 0x3040, H3_EGL_ES3_BIT = 0x40,
    H3_EGL_RED = 0x3024, H3_EGL_GREEN = 0x3023, H3_EGL_BLUE = 0x3022, H3_EGL_ALPHA = 0x3021,
    H3_EGL_MAJOR = 0x3098, H3_EGL_MINOR = 0x30fb, H3_EGL_ES_API = 0x30a0,
    H3_EGL_ANGLE = 0x3202, H3_EGL_TYPE = 0x3203, H3_EGL_METAL = 0x3489,
    H3_EGL_DEVICE = 0x322c, H3_EGL_METAL_DEVICE = 0x34a6
};

typedef void (*Hv3Proc)(void);
typedef struct {
    void *library, *gles, *display, *config, *bootstrap, *saved;
    unsigned (*initialize)(void *, int *, int *);
    unsigned (*terminate)(void *);
    unsigned (*bindAPI)(unsigned);
    unsigned (*chooseConfig)(void *, const int *, void **, int, int *);
    void *(*createContext)(void *, void *, void *, const int *);
    unsigned (*destroyContext)(void *, void *);
    void *(*getCurrentContext)(void);
    unsigned (*makeCurrent)(void *, void *, void *, void *);
    const char *(*queryString)(void *, int);
    Hv3Proc (*getProcAddress)(const char *);
    int (*getError)(void);
} Hv3EGL;

static int has_extension(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *s = list; s && (s = strstr(s, name)); s += n)
        if ((s == list || s[-1] == ' ') && (!s[n] || s[n] == ' ')) return 1;
    return 0;
}

static int metal_available(Hv3EGL *e) {
    typedef unsigned (*Query)(void *, int, intptr_t *);
    typedef const char *(*DeviceString)(void *, int);
    Query getDevice = (Query)e->getProcAddress("eglQueryDisplayAttribEXT");
    Query getMetal = (Query)e->getProcAddress("eglQueryDeviceAttribEXT");
    DeviceString extensions = (DeviceString)e->getProcAddress("eglQueryDeviceStringEXT");
    intptr_t device = 0, metal = 0;
    return getDevice && getMetal && extensions &&
           getDevice(e->display, H3_EGL_DEVICE, &device) && device &&
           has_extension(extensions((void *)device, H3_EGL_EXTENSIONS), "EGL_ANGLE_device_metal") &&
           getMetal((void *)device, H3_EGL_METAL_DEVICE, &metal) && metal;
}

static void *display_for(void *cookie) {
    Hv3EGL *e = ((Hv3 *)cookie)->runtime;
    return e ? e->display : NULL;
}

static void *create_context(void *cookie, int head, struct virgl_renderer_gl_ctx_param *param) {
    Hv3EGL *e = ((Hv3 *)cookie)->runtime;
    /* virgl probes desktop versions before ES. Never report a higher
       version than the implementation accepted. */
    if (!e || head != 0 || !param || param->major_ver != 3 ||
        param->minor_ver < 0 || param->minor_ver > 2) return NULL;
    if (!e->bindAPI(H3_EGL_ES_API)) return NULL;
    void *share = param->shared ? e->getCurrentContext() : NULL;
    if (param->shared && !share) return NULL;
    const int attributes[] = {H3_EGL_MAJOR, 3, H3_EGL_MINOR, param->minor_ver, H3_EGL_NONE};
    return e->createContext(e->display, e->config, share, attributes);
}

static int set_current(void *cookie, int head, void *context) {
    Hv3EGL *e = ((Hv3 *)cookie)->runtime;
    if (!e || head != 0) return -EINVAL;
    if (!e->bindAPI(H3_EGL_ES_API) ||
        !e->makeCurrent(e->display, NULL, NULL, context)) return -EIO;
    e->saved = context;
    return 0;
}

static void destroy_context(void *cookie, void *context) {
    Hv3EGL *e = ((Hv3 *)cookie)->runtime;
    if (!e || !context || context == e->bootstrap) return;
    if (e->saved == context) e->saved = e->bootstrap;
    if (e->getCurrentContext() == context) set_current(cookie, 0, e->bootstrap);
    e->destroyContext(e->display, context);
}

/* The device lock serializes virgl entry. EGL bindings are thread-local,
   so release them at each dispatch boundary when vCPUs can migrate. */
int hv3_egl_bind(Hv3 *g) {
    Hv3EGL *e = g ? g->runtime : NULL;
    if (!e || !e->bootstrap) return -EINVAL;
    void *context = e->saved ? e->saved : e->bootstrap;
    if (e->getCurrentContext() == context) return 0;
    return set_current(g, 0, context);
}

void hv3_egl_unbind(Hv3 *g) {
    Hv3EGL *e = g ? g->runtime : NULL;
    if (!e || !e->display || !e->getCurrentContext()) return;
    if (!e->makeCurrent(e->display, NULL, NULL, NULL))
        fprintf(stderr, "winvm: EGL release failed (%#x)\n", e->getError());
}

void hv3_egl_close(Hv3 *g) {
    Hv3EGL *e = g ? g->runtime : NULL;
    if (!e) return;
    if (e->display) {
        hv3_egl_unbind(g);
        if (e->bootstrap) e->destroyContext(e->display, e->bootstrap);
        e->terminate(e->display);
    }
    g->callbacks.make_current = NULL;
    g->callbacks.create_gl_context = NULL;
    g->callbacks.destroy_gl_context = NULL;
    g->callbacks.get_egl_display = NULL;
    g->runtime = NULL;
    if (e->gles) dlclose(e->gles);
    if (e->library) dlclose(e->library);
    free(e);
}

static void *framework(NSString *name) {
    NSString *dir = NSBundle.mainBundle.privateFrameworksPath;
    if (!dir) return NULL;
    NSString *bundle = [dir stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"framework"]];
    return dlopen([bundle stringByAppendingPathComponent:name].fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
}

int hv3_egl_init(Hv3 *g) {
    if (!g || g->runtime) return -EINVAL;
    Hv3EGL *e = calloc(1, sizeof *e);
    if (!e) return -ENOMEM;
    g->runtime = e;
    const char *phase = "framework loading";
    @autoreleasepool {
        e->library = framework(@"EGL");
        if (e->library) e->gles = framework(@"GLESv2");
    }
    if (!e->library || !e->gles) goto fail;
#define EGL_LOAD(member, symbol) do { \
        phase = #symbol; \
        e->member = (__typeof__(e->member))dlsym(e->library, #symbol); \
        if (!e->member) goto fail; \
    } while (0)
    EGL_LOAD(initialize, eglInitialize);
    EGL_LOAD(terminate, eglTerminate);
    EGL_LOAD(bindAPI, eglBindAPI);
    EGL_LOAD(chooseConfig, eglChooseConfig);
    EGL_LOAD(createContext, eglCreateContext);
    EGL_LOAD(destroyContext, eglDestroyContext);
    EGL_LOAD(getCurrentContext, eglGetCurrentContext);
    EGL_LOAD(makeCurrent, eglMakeCurrent);
    EGL_LOAD(queryString, eglQueryString);
    EGL_LOAD(getProcAddress, eglGetProcAddress);
    EGL_LOAD(getError, eglGetError);
#undef EGL_LOAD
    phase = "ANGLE Metal display";
    typedef void *(*PlatformDisplay)(unsigned, void *, const int *);
    PlatformDisplay display = (PlatformDisplay)e->getProcAddress("eglGetPlatformDisplayEXT");
    const int attributes[] = {H3_EGL_TYPE,H3_EGL_METAL,H3_EGL_NONE};
    if (!display || !(e->display = display(H3_EGL_ANGLE,NULL,attributes))) goto fail;
    if (!e->initialize(e->display,NULL,NULL)) {
        e->display = NULL;
        goto fail;
    }
    phase = "surfaceless ES3 and native Metal device support";
    const char *ext = e->queryString(e->display,H3_EGL_EXTENSIONS);
    if (!has_extension(ext,"EGL_KHR_surfaceless_context") ||
        !has_extension(ext,"EGL_KHR_create_context") || !metal_available(e)) goto fail;
    phase = "ES3 configuration";
    const int cfg[] = {H3_EGL_SURFACE_TYPE,H3_EGL_PBUFFER_BIT,H3_EGL_RENDERABLE_TYPE,H3_EGL_ES3_BIT,
                       H3_EGL_RED,8,H3_EGL_GREEN,8,H3_EGL_BLUE,8,H3_EGL_ALPHA,8,H3_EGL_NONE};
    int n = 0;
    if (!e->chooseConfig(e->display,cfg,&e->config,1,&n) || n != 1 || !e->config) goto fail;
    phase = "bootstrap context";
    struct virgl_renderer_gl_ctx_param request = {.version=2, .major_ver=3, .minor_ver=0};
    e->bootstrap = create_context(g,0,&request);
    if (!e->bootstrap || hv3_egl_bind(g)) goto fail;
    g->callbacks.version = 4;
    g->callbacks.get_egl_display = display_for;
    g->callbacks.make_current = set_current;
    g->callbacks.create_gl_context = create_context;
    g->callbacks.destroy_gl_context = destroy_context;
    return 0;
fail:
    fprintf(stderr, "winvm: WDDM EGL unavailable during %s (%#x)\n", phase, e->getError ? e->getError() : 0);
    hv3_egl_close(g);
    return -EIO;
}
