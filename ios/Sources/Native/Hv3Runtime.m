// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#include "gpu3d.h"
#include "machine.h"
#include <sys/resource.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* virglrenderer has process-global state. Keep the framework images loaded
   so pending Metal completions cannot outlive their code. Renderer sessions,
   resources and EGL bindings are still torn down on VM shutdown. */
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static Hv3 *owner;
static void *virgl, *dxmt, *loader, *icd;
static int has_vulkan;
static void (*_Atomic shared_stats)(uint64_t [4]);
static void (*_Atomic order_stats)(uint64_t [H3_ORDER_COUNTS]);
/* 0 idle. A failed startup retains the last attempted stage: 1 frameworks,
   2 ANGLE, 3 renderer, 4 Neptune. 5 and 6 indicate a live renderer,
   respectively without and with an enumerated Vulkan device. */
static int runtime_phase;

void hv3_order_stats(uint64_t out[H3_ORDER_COUNTS]) {
    memset(out, 0, H3_ORDER_COUNTS * sizeof *out);
    void (*read)(uint64_t [H3_ORDER_COUNTS]) = atomic_load_explicit(&order_stats, memory_order_acquire);
    if (read) read(out);
}

void hv3_shared_stats(uint64_t out[4]) {
    memset(out, 0, 4 * sizeof(*out));
    void (*read)(uint64_t [4]) = atomic_load_explicit(&shared_stats, memory_order_acquire);
    if (read) read(out);
}

int hv3_runtime_status(void) {
    return __atomic_load_n(&runtime_phase, __ATOMIC_RELAXED);
}

static void stage(int phase) {
    __atomic_store_n(&runtime_phase, phase, __ATOMIC_RELAXED);
}

static NSString *framework_path(NSString *name) {
    NSString *dir = NSBundle.mainBundle.privateFrameworksPath;
    NSString *bundle = [dir stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"framework"]];
    return [bundle stringByAppendingPathComponent:name];
}

static int load_image(void **handle, NSString *name) {
    if (*handle) return 0;
    NSString *path = framework_path(name);
    if (path) *handle = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (*handle) return 0;
    fprintf(stderr, "winvm: cannot load bundled %s framework\n", name.UTF8String);
    return -ENOENT;
}

static int load_renderer(Hv3 *g) {
    NSString *path = framework_path(@"dxmt-native");
    if (!path || setenv("ANGLE_DEFAULT_PLATFORM", "metal", 1) ||
        setenv("NPT_BACKEND", "dxmt", 1) ||
        setenv("NPT_D3D11_LIBRARY_PATH", path.fileSystemRepresentation, 1) ||
        setenv("NPT_DXGI_LIBRARY_PATH", path.fileSystemRepresentation, 1) ||
        setenv("NPT_D3D12_LIBRARY_PATH", path.fileSystemRepresentation, 1) ||
        setenv("NPT_CAPSET_D3D12", "0", 1)) return -EINVAL;
    if (load_image(&dxmt, @"dxmt-native") || load_image(&virgl, @"virglrenderer.1")) return -ENOENT;
    /* The pinned virglrenderer and DXMT use directx-native ABI 1. */
    uint32_t (*version)(void) = (uint32_t (*)(void))dlsym(dxmt, "dxmt_native_abi_version");
    if (!version || version() != 1 || !dlsym(dxmt, "D3D11CreateDevice") ||
        !dlsym(dxmt, "CreateDXGIFactory1") || !dlsym(dxmt, "dxmt_event_create") ||
        !dlsym(dxmt, "dxmt_event_close") || !dlsym(dxmt, "dxmt_event_dup_fd")) {
        fprintf(stderr, "winvm: DXMT Direct3D 11 ABI mismatch\n");
        return -ENOTSUP;
    }
    /* Optional: only this app's own build of the backend counts them. */
    atomic_store_explicit(&shared_stats,
        (void (*)(uint64_t [4]))dlsym(dxmt, "dxmt_shared_stats"), memory_order_release);
    atomic_store_explicit(&order_stats,
        (void (*)(uint64_t [H3_ORDER_COUNTS]))dlsym(dxmt, "dxmt_order_stats"), memory_order_release);
#define LOAD_ENTRY(name) do { \
        g->api.name = (__typeof__(g->api.name))dlsym(virgl, "virgl_renderer_" #name); \
        if (!g->api.name) { \
            fprintf(stderr, "winvm: missing virgl_renderer_" #name "\n"); \
            return -ENOTSUP; \
        } \
    } while (0);
    HV3_FUNCS(LOAD_ENTRY)
#undef LOAD_ENTRY
    return 0;
}

/* Use the Vulkan loader, including its packaged ICD selection. A linked
   loader or a syntactically valid Venus capset alone proves no GPU exists.
   The iOS SDK does not supply Vulkan headers. Only the stable instance
   creation and enumeration ABI is needed for this optional probe. */
typedef struct {
    uint32_t type;
    const void *next;
    uint32_t flags;
    const void *app;
    uint32_t layerCount;
    const char *const *layers;
    uint32_t extensionCount;
    const char *const *extensions;
} Hv3VkCreateInfo;
_Static_assert(sizeof(Hv3VkCreateInfo) == 64, "Vulkan instance creation ABI");

static int probe_vulkan(void) {
    NSString *path = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"vulkan/icd.d/MoltenVK_icd.json"];
    if (!path || ![NSFileManager.defaultManager isReadableFileAtPath:path] ||
        setenv("VK_DRIVER_FILES", path.fileSystemRepresentation, 1) ||
        load_image(&loader, @"vulkan.1") || load_image(&icd, @"MoltenVK")) return 0;
    typedef int32_t (*Create)(const Hv3VkCreateInfo *, const void *, void **);
    typedef int32_t (*Enumerate)(void *, uint32_t *, void **);
    typedef void (*Destroy)(void *, const void *);
    Create create = (Create)dlsym(loader, "vkCreateInstance");
    Enumerate enumerate = (Enumerate)dlsym(loader, "vkEnumeratePhysicalDevices");
    Destroy destroy = (Destroy)dlsym(loader, "vkDestroyInstance");
    if (!create || !enumerate || !destroy) return 0;
    const char *extension = "VK_KHR_portability_enumeration";
    const Hv3VkCreateInfo info = {.type = 1, .flags = 1, .extensionCount = 1, .extensions = &extension};
    void *instance = NULL;
    if (create(&info, NULL, &instance) != 0 || !instance) return 0;
    uint32_t count = 0;
    int available = enumerate(instance, &count, NULL) == 0 && count > 0;
    destroy(instance, NULL);
    return available;
}

int hv3_venus_available(Hv3 *g) {
    return g && g == owner && has_vulkan;
}

/* Context creation is asynchronous on the render-server side. A round
   trip on Neptune's CPU timeline verifies its worker and shared mappings
   before allowing any Windows queue traffic. Guest fences have their own
   callback, installed only after this temporary context is destroyed. */
static int probe_signaled;
static void probe_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t token) {
    (void)cookie;
    if (ctx == 1 && ring == 0 && token == 1)
        __atomic_store_n(&probe_signaled, 1, __ATOMIC_RELEASE);
}

static int probe_neptune(Hv3 *g) {
    static const char name[] = "WindowsiOS";
    __atomic_store_n(&probe_signaled, 0, __ATOMIC_RELEASE);
    int rc = g->api.context_create_with_flags(1, 7, sizeof(name)-1, name);
    if (rc) return rc;
    rc = g->api.context_create_fence(1, 0, 0, 1);
    if (!rc) {
        const struct timespec pause = {0, 1000000};
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        rc = -ETIMEDOUT;
        do {
            g->api.poll();
            if (__atomic_load_n(&probe_signaled, __ATOMIC_ACQUIRE)) {
                rc = 0;
                break;
            }
            nanosleep(&pause,NULL);
        } while (clock_gettime_nsec_np(CLOCK_MONOTONIC)-start < 2000000000ull);
    }
    g->api.context_destroy(1);
    return rc;
}

static void cleanup(Hv3 *g, int initialized) {
    if (initialized) {
        if (hv3_egl_bind(g)) fprintf(stderr, "winvm: WDDM teardown EGL rebind failed\n");
        g->api.cleanup(g);
    }
    hv3_egl_close(g);
    memset(&g->api, 0, sizeof(g->api));
    memset(&g->callbacks, 0, sizeof(g->callbacks));
    owner = NULL;
    has_vulkan = 0;
}

int hv3_runtime_init(Hv3 *g) {
    if (!g) return -EINVAL;
    pthread_mutex_lock(&lifecycle);
    if (owner) {
        pthread_mutex_unlock(&lifecycle);
        return -EBUSY;
    }
    int rc;
    @autoreleasepool {
        const char *phase = "frameworks";
        // Each desktop client owns synchronization pipes and shared memory
        // descriptors. Stay within the process hard limit.
        struct rlimit files;
        if (!getrlimit(RLIMIT_NOFILE, &files) && files.rlim_cur < 4096) {
            files.rlim_cur = MIN(files.rlim_max, (rlim_t)4096);
            (void)setrlimit(RLIMIT_NOFILE, &files);
        }
        int initialized = 0;
        hv3_errors_reset();
        stage(1);
        rc = load_renderer(g);
        if (!rc) {
            has_vulkan = probe_vulkan();
            phase = "ANGLE";
            stage(2);
            rc = hv3_egl_init(g);
        }
        if (!rc) {
            phase = "threaded renderer";
            stage(3);
            g->callbacks.version = VIRGL_RENDERER_CALLBACKS_VERSION;
            g->callbacks.write_fence = hv3_fence;
            g->callbacks.write_context_fence = probe_fence;
            int flags = VIRGL_RENDERER_USE_GLES | VIRGL_RENDERER_THREAD_SYNC |
                VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_NEPTUNE |
                VIRGL_RENDERER_NATIVE_SHARE_TEXTURE | VIRGL_RENDERER_ASYNC_FENCE_CB;
            if (has_vulkan) flags |= VIRGL_RENDERER_VENUS;
            rc = g->api.init(g, flags, &g->callbacks);
            initialized = !rc;
        }
        if (!rc) {
            phase = "Neptune context/fence";
            stage(4);
            rc = probe_neptune(g);
        }
        if (rc) {
            fprintf(stderr, "winvm: WDDM startup failed at %s (%d)\n", phase, rc);
            cleanup(g, initialized);
        } else {
            g->callbacks.write_context_fence = hv3_context_fence;
            g->notify_ready = hv_machine_wake;
            g->api.force_ctx_0();
            owner = g;
            stage(has_vulkan ? 6 : 5);
            fprintf(stderr, "winvm: WDDM Neptune probe passed, Vulkan device %s\n",
                    has_vulkan ? "available" : "unavailable");
        }
    }
    pthread_mutex_unlock(&lifecycle);
    return rc;
}

void hv3_make_current(Hv3 *g) {
    if (g && g == owner && hv3_egl_bind(g) == 0) g->api.force_ctx_0();
}

void hv3_runtime_close(Hv3 *g) {
    pthread_mutex_lock(&lifecycle);
    @autoreleasepool {
        if (g && g == owner) {
            cleanup(g, 1);
            stage(0);
        }
    }
    pthread_mutex_unlock(&lifecycle);
}
