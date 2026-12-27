/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "winvm.h"

#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>
#include <os/lock.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "audio_mac.h"
#include "dispatch.h"
#include "net_slirp.h"
#include "share.h"
#if HV_WDDM
#include "virtio_gpu.h"
#include "gpu3d_display.h"
#endif
#if TARGET_OS_IPHONE
#include "gpu_link.h"
#endif

static HvMachine m;
static HvCpu cpus[HV_MAX_CPUS];
static pthread_t sec_threads[HV_MAX_CPUS];
static pthread_t kicker;
static int kicker_started;
static int ncpus = 1;
static HvWinVirt board;
static HvDisk disk0 = {.fd = -1};
static HvDisk disk1 = {.fd = -1};
static int net_on;
static int share_on;
static _Atomic int stop_requested;

static os_unfair_lock display_lock = OS_UNFAIR_LOCK_INIT;
static CFTypeRef display_layer;
static int display_layer_set;
static unsigned display_frame_limit = 60;
static _Atomic(HvFbDisplay *) display_fb;

#if HV_WDDM
/* The main thread and the diagnostics queue may still be reading counters
   when the VM stops. Publish only complete devices and withdraw them before
   renderer shutdown. Never hold this lock across a GPU or device call that
   can wait for rendering. */
static os_unfair_lock gpu_stats_lock = OS_UNFAIR_LOCK_INIT;
static HvVirtio *stats_gpu;
static void publish_gpu(HvVirtio *v) {
    os_unfair_lock_lock(&gpu_stats_lock);
    stats_gpu = v;
    os_unfair_lock_unlock(&gpu_stats_lock);
}
#endif

uint32_t hv_winvm_wddm_error(void) {
    uint32_t err = 0;
#if HV_WDDM
    os_unfair_lock_lock(&gpu_stats_lock);
    err = hv_virtio_gpu_last_error(stats_gpu);
    os_unfair_lock_unlock(&gpu_stats_lock);
#endif
    return err;
}

int hv_winvm_wddm_stats(uint64_t *commands, uint64_t *submits, uint64_t *errors) {
    int status = 0;
    uint64_t count = 0, sent = 0, failed = 0;
#if HV_WDDM
    os_unfair_lock_lock(&gpu_stats_lock);
    if (stats_gpu) {
        status = hv_virtio_gpu_status(stats_gpu);
        if (commands || submits || errors)
            hv_virtio_gpu_stats(stats_gpu, &count, &sent, &failed);
    }
    os_unfair_lock_unlock(&gpu_stats_lock);
#endif
    if (commands) *commands = count;
    if (submits) *submits = sent;
    if (errors) *errors = failed;
    return status;
}

static void (*exit_cb)(int reason);

int hv_winvm_share_up(void) { return share_on; }
HvMachine *hv_winvm_machine(void) { return &m; }
HvWinVirt *hv_winvm_board(void) { return &board; }

const char *hv_winvm_reason_name(int r) {
    switch (r) {
    case HV_EXIT_HALT: return "halt";
    case HV_EXIT_WFI: return "wfi with nothing to wake it";
    case HV_EXIT_UNSUPPORTED: return "unsupported instruction";
    case HV_EXIT_FAULT_LOOP: return "fault loop on exception vector";
    default: return "other";
    }
}

static void board_poll(void) {
    if (net_on) hv_net_poll();
}

static int fail(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}

static struct sigaction prior_ill, prior_bus, prior_segv;
static void on_ill(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    uint64_t rx = (uint64_t)(uintptr_t)m.jit.base;
    uint64_t size = (uint64_t)m.jit.capacity * 4;
    int in_rx = pc >= rx && pc < rx + size;
    if (sig == SIGILL || in_rx) {
        fprintf(stderr, "winvm: signal %d in JIT: host_pc=%llx (rx=%llx +%lld) addr=%p\n",
                sig, (unsigned long long)pc, (unsigned long long)rx, (long long)(pc - rx), info->si_addr);
        for (int i = 0; i < ncpus; i++) {
            fprintf(stderr, "  cpu %d: guest_pc=%llx el=%u sctlr=%llx\n",
                    i, (unsigned long long)cpus[i].pc, cpus[i].el, (unsigned long long)cpus[i].sctlr_el1);
        }
        fflush(stderr);
    }
    struct sigaction *prior = sig == SIGILL ? &prior_ill : sig == SIGBUS ? &prior_bus : &prior_segv;
    sigaction(sig, prior, NULL);
}

static void prepare_cpu_thread(void) {
    static __thread int done;
    if (done) return;
    done = 1;
    stack_t ss = {.ss_sp = malloc(1u << 16), .ss_size = 1u << 16, .ss_flags = 0};
    if (ss.ss_sp) sigaltstack(&ss, NULL);
    sigset_t set;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGBUS);
    sigdelset(&set, SIGILL);
    sigdelset(&set, SIGTRAP);
    sigdelset(&set, SIGFPE);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    const char *q = getenv("HV_QOS");
#if TARGET_OS_IPHONE
    /* Schedule guest vCPUs on P-cores while staying strictly below UI (USER_INTERACTIVE) */
    qos_class_t c = QOS_CLASS_USER_INITIATED;
#else
    qos_class_t c = QOS_CLASS_USER_INTERACTIVE;
#endif
    if (q && !strcmp(q, "ui")) c = QOS_CLASS_USER_INTERACTIVE;
    else if (q && !strcmp(q, "init")) c = QOS_CLASS_USER_INITIATED;
    else if (q && !strcmp(q, "default")) c = QOS_CLASS_DEFAULT;
    if (c != QOS_CLASS_DEFAULT) pthread_set_qos_class_self_np(c, 0);
}

void hv_winvm_set_display_layer(void *layer) {
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&display_lock);
    CFTypeRef previous = display_layer;
    display_layer = retained;
    display_layer_set = 1;
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    if (fb) hv_fb_metal_set_layer(fb, layer, display_frame_limit);
    os_unfair_lock_unlock(&display_lock);
    if (previous) CFRelease(previous);
}

void hv_winvm_set_display_frame_limit(unsigned fps) {
    if (fps == 0 || fps > 120) return;
    os_unfair_lock_lock(&display_lock);
    if (display_frame_limit != fps) {
        display_frame_limit = fps;
        HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
        hv_fb_metal_set_frame_limit(fb, fps);
    }
    os_unfair_lock_unlock(&display_lock);
}

int hv_winvm_display_size(uint32_t *w, uint32_t *h) {
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    if (!fb) return -1;
    const uint8_t *px = NULL;
    uint32_t fw = 0, fh = 0, st = 0;
#if HV_WDDM
    if (hv3_firmware_forced()) {
        /* The recovery view must use firmware coordinates even when the
           driver left an extended VirtIO monitor attached. */
        pthread_mutex_lock(&fb->mu);
        if (fb->active && fb->fb_host) {
            fw = fb->width;
            fh = fb->height;
        }
        pthread_mutex_unlock(&fb->mu);
        if (!fw || !fh) return -1;
        if (w) *w = fw;
        if (h) *h = fh;
        return 0;
    }
    if (hv3_display_size(&fw, &fh)) {
        if (w) *w = fw;
        if (h) *h = fh;
        return 0;
    }
#endif
    if (hv_fb_display_lock_frame(fb, &px, &fw, &fh, &st, NULL) != 0) return -1;
    hv_fb_display_unlock_frame(fb);
    if (w) *w = fw;
    if (h) *h = fh;
    return 0;
}

uint64_t hv_winvm_display_frames(void) {
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    return fb ? hv_fb_metal_frames(fb) : 0;
}

int hv_winvm_save_png(const char *path) {
    HvFbDisplay *fb = atomic_load_explicit(&display_fb, memory_order_acquire);
    return fb ? hv_fb_save_png(fb, path) : -1;
}

int hv_winvm_create(const HvWinVmConfig *c, char *err, size_t errlen) {
    if (!c || !c->code_fd || !c->vars_fd)
        return fail(err, errlen, "UEFI firmware (code.fd) and NVRAM (vars.fd) are required.");

    atomic_store(&stop_requested, 0);
#if HV_WDDM
    publish_gpu(NULL);
#endif

    struct sigaction ill = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    ill.sa_sigaction = on_ill;
    sigaction(SIGILL, &ill, &prior_ill);
    sigaction(SIGBUS, &ill, &prior_bus);
    sigaction(SIGSEGV, &ill, &prior_segv);
    signal(SIGPIPE, SIG_IGN);

    HvDisk *d0_ptr = NULL, *d1_ptr = NULL;
    if (c->disk0 && *c->disk0) {
        if (hv_disk_open(&disk0, c->disk0, 0, 0) != 0)
            return fail(err, errlen, "Cannot open primary NVMe disk image.");
        d0_ptr = &disk0;
    }
    if (c->disk1 && *c->disk1) {
        if (hv_disk_open(&disk1, c->disk1, 0, 1) != 0)
            return fail(err, errlen, "Cannot open secondary/installer disk image.");
        d1_ptr = &disk1;
    }

    size_t jit = c->jit_bytes ? c->jit_bytes : ((size_t)768 << 20);
    int r = c->jit_rx ? hv_machine_init_jit(&m, c->jit_rx, c->jit_rw, jit) : hv_machine_init(&m, jit);
    if (r != 0) return fail(err, errlen, "Cannot initialize ARM64 JIT region (is JIT active?).");

#if TARGET_OS_IPHONE
    /* Defer synchronous guest NVMe FLUSH fsyncs on iOS APFS NAND; explicit host checkpoints call hv_disk_sync(). */
    if (!getenv("HV_FLUSH")) hv_knob[HV_K_FLUSH] = 1;
    /* Waking a sleeping thread costs about this much here. */
    if (!getenv("HV_WFI_SPIN")) hv_knob[HV_K_WFI_SPIN] = 40;
#endif

    m.log = c->log;
    m.allow_el0_currentel = 1;
    m.stats_interval = c->stats_interval;
    if (getenv("HV_SLOW_MEM")) m.slow_mem = 1;
    ncpus = c->ncpus < 1 ? 1 : c->ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : c->ncpus;
    m.big_lock_on = ncpus > 1 && getenv("HV_BIG_LOCK") != NULL;

    uint64_t ram_bytes = (c->ram_mb ? c->ram_mb : 4096ULL) << 20;
    static const uint8_t mac[6] = {0x02, 0x57, 0x49, 0x4e, 0x00, 0x01};
    if (hv_winvirt_create(&board, &m, cpus, ncpus, ram_bytes, c->prealloc_ram, c->code_fd, c->vars_fd,
                          d0_ptr, d1_ptr, mac, c->enable_sound, c->enable_virtual_display) != 0) {
#if HV_WDDM
        if (board.gpu) hv_virtio_gpu_stop(board.gpu);
#endif
        return fail(err, errlen, "Cannot create virtual ARM64 Windows board (insufficient RAM or missing firmware).");
    }
#if HV_WDDM
    publish_gpu(board.gpu);
#endif
    hv_winvirt_reset_cpu(&board);

    share_on = 0;
    hv_net_set_share_socket(NULL);
    if (c->share_dir && *c->share_dir && c->share_sock && *c->share_sock) {
        if (hv_share_start(c->share_dir, c->share_sock, NULL) == 0) {
            hv_net_set_share_socket(c->share_sock);
            share_on = 1;
        }
    }
    if (board.net && !c->no_net) {
#if TARGET_OS_IPHONE
        /* share_sock is an app-private temporary path, outside Documents.
           Use a sibling even if the shared-folder server did not start. */
        char gpu_path[256];
        int n = c->share_sock && *c->share_sock
            ? snprintf(gpu_path, sizeof gpu_path, "%s.g", c->share_sock) : -1;
        hv_net_set_gpu_socket(n > 0 && (size_t)n < sizeof gpu_path ? gpu_path : NULL);
#endif
        if (hv_net_attach(&m, board.net) == 0) net_on = 1;
        else fprintf(stderr, "winvm: user-mode SLIRP networking unavailable\n");
    }
    if (board.hda && c->enable_sound) hv_audio_attach_hda(board.hda);
    board.poll = board_poll;

    os_unfair_lock_lock(&display_lock);
    if (display_layer_set && board.fb) hv_fb_metal_set_layer(board.fb, (void *)display_layer, display_frame_limit);
    atomic_store_explicit(&display_fb, board.fb, memory_order_release);
    os_unfair_lock_unlock(&display_lock);

    return 0;
}

static void *kicker_thread(void *unused) {
    (void)unused;
    /* Hardly runs, and late kicks are late devices. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#if TARGET_OS_IPHONE
    useconds_t interval = 2500;
#else
    useconds_t interval = 1000;
#endif
    while (!atomic_load_explicit(&stop_requested, memory_order_relaxed)) {
        usleep(interval);
        if (atomic_load_explicit(&stop_requested, memory_order_relaxed)) break;
#if TARGET_OS_IPHONE
        // Parked CPUs wait on their timer deadlines and are signalled by device interrupts.
        int active = 0;
        for (int i = 0; i < ncpus && !active; i++)
            active = __atomic_load_n(&m.percpu[i].active, __ATOMIC_RELAXED);
        interval = active ? 2500 : 10000;
        if (!active) continue;
#endif
        hv_machine_kick_all(&m);
    }
    return NULL;
}

static void *secondary_thread(void *arg) {
    HvCpu *c = arg;
    prepare_cpu_thread();
    int r = hv_run(c);
    if (!c->halted) {
        fprintf(stderr, "winvm: cpu %u stopped (%s) at pc=%llx el=%u\n",
                c->index, hv_winvm_reason_name(r), (unsigned long long)c->pc, c->el);
    }
    return NULL;
}

static void spawn_secondaries(void) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    for (int i = 1; i < ncpus; i++) {
        pthread_create(&sec_threads[i], &attr, secondary_thread, &cpus[i]);
    }
    pthread_attr_destroy(&attr);
}

static void join_secondaries(void) {
    for (int i = 1; i < ncpus; i++) {
        cpus[i].halted = 1;
        hv_cpu_wake(&cpus[i]);
    }
    hv_machine_kick_all(&m);
    for (int i = 1; i < ncpus; i++) {
        if (sec_threads[i]) {
            pthread_join(sec_threads[i], NULL);
            sec_threads[i] = 0;
        }
    }
}

void hv_winvm_flush_disks(void) {
    if (disk0.fd >= 0) hv_disk_sync(&disk0);
}

int hv_winvm_run_cpu0(void) {
    prepare_cpu_thread();
    for (;;) {
        int r = hv_run(&cpus[0]);
        hv_winvm_flush_disks();
        /* PSCI SYSTEM_RESET sets halted == 2: perform warm reboot without tearing down RAM/JIT! */
        if (cpus[0].halted == 2 && !atomic_load(&stop_requested)) {
#if TARGET_OS_IPHONE
            glink_reset();
#endif
            fprintf(stderr, "winvm: guest requested PSCI SYSTEM_RESET — rebooting...\n");
            join_secondaries();
            if (board.nvme0) hv_nvme_quiesce(board.nvme0);
            if (board.nvme1) hv_nvme_quiesce(board.nvme1);
            if (board.gpu) hv_virtio_reset(board.gpu); /* before the GIC: its thread may be raising an interrupt */
            /* Reset GIC, ITS, PCIe, and pflash state for warm reboot */
            if (board.gic) {
                pthread_mutex_lock(&board.gic->mu);
                board.gic->ctlr = 0;
                memset(board.gic->enabled, 0, sizeof board.gic->enabled);
                memset(board.gic->latch, 0, sizeof board.gic->latch);
                memset(board.gic->level, 0, sizeof board.gic->level);
                memset(board.gic->active, 0, sizeof board.gic->active);
                memset(board.gic->spi_on, 0, sizeof board.gic->spi_on);
                for (int c = 0; c < HV_MAX_CPUS; c++) {
                    memset(&board.gic->cpu[c], 0, sizeof board.gic->cpu[c]);
                    board.gic->cpu[c].waker = 6;
                    for (int q = 0; q < 16; q++) board.gic->cpu[c].edge[q] = 1;
                    m.percpu[c].irq_line = 0;
                    m.percpu[c].fiq_line = 0;
                }
                pthread_mutex_unlock(&board.gic->mu);
            }
            hv_gicv3_its_reset(board.its);
            hv_pcie_reset(board.pcie);
            if (board.flash1) {
                board.flash1->cmd = 0xff;
                board.flash1->wcycle = 0;
                board.flash1->status = 0x80;
            }
            if (board.fb) {
                pthread_mutex_lock(&board.fb->mu);
                board.fb->active = 0;
                pthread_mutex_unlock(&board.fb->mu);
            }
            hv_winvirt_reset_cpu(&board);
            __atomic_store_n(&m.flush_pending, 1, __ATOMIC_SEQ_CST);
            spawn_secondaries();
            continue;
        }
        atomic_store(&stop_requested, 1);
#if TARGET_OS_IPHONE
        glink_set_active(0);
#endif
        if (kicker_started) {
            pthread_join(kicker, NULL);
            kicker_started = 0;
        }
        return r;
    }
}

static void finish_vm(void) {
    atomic_store(&stop_requested, 1);
    if (kicker_started) {
        pthread_join(kicker, NULL);
        kicker_started = 0;
    }
    join_secondaries();
    if (board.nvme0) hv_nvme_stop(board.nvme0);
    if (board.nvme1) hv_nvme_stop(board.nvme1);
    hv_winvm_flush_disks();
    if (net_on) {
        hv_net_detach();
        net_on = 0;
    }
#if HV_WDDM
    publish_gpu(NULL);
    if (board.gpu) hv_virtio_gpu_stop(board.gpu);
#endif
    if (board.gpu) hv_virtio_reset(board.gpu);
}

static void *cpu0_thread(void *unused) {
    (void)unused;
    int r = hv_winvm_run_cpu0();
    finish_vm();
    if (exit_cb) exit_cb(r);
    return NULL;
}

void hv_winvm_start(int spawn_cpu0, void (*on_exit)(int reason)) {
    exit_cb = on_exit;
    spawn_secondaries();
    kicker_started = pthread_create(&kicker, NULL, kicker_thread, NULL) == 0;
    if (spawn_cpu0) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        pthread_t ct;
        int rc = pthread_create(&ct, &attr, cpu0_thread, NULL);
        pthread_attr_destroy(&attr);
        if (rc) {
            fprintf(stderr, "winvm: cannot start primary CPU: %s\n", strerror(rc));
            hv_winvm_stop();
            finish_vm();
            if (exit_cb) exit_cb(HV_EXIT_HALT);
            return;
        }
        pthread_detach(ct);
    }
}

void hv_winvm_stop(void) {
    atomic_store(&stop_requested, 1);
#if TARGET_OS_IPHONE
    glink_set_active(0);
#endif
    hv_audio_shutdown();
    for (int i = 0; i < ncpus; i++) cpus[i].halted = 3;
    hv_machine_kick_all(&m);
    for (int i = 0; i < ncpus; i++) hv_cpu_wake(&cpus[i]);
    hv_winvm_flush_disks();
}

void hv_winvm_power_button(void) {
    hv_winvirt_power_button(&board);
}

void hv_winvm_key_hid(uint8_t usage, int down) {
    if (board.usb) hv_xhci_key(board.usb, usage, down);
}

void hv_winvm_key_linux(uint16_t code, int down) {
    if (board.usb) hv_xhci_key_linux(board.usb, code, down);
}

void hv_winvm_mouse(int dx,int dy,uint8_t buttons,int8_t wheel) {
    if (board.usb) hv_xhci_mouse(board.usb,dx,dy,buttons,wheel);
}

int hv_winvm_mouse_ready(void) {
    HvXhci *x=board.usb;
    if (!x) return 0;
    pthread_mutex_lock(&x->mu);
    int slot=x->mouse_slot;
    int active=slot>=1 && slot<=HV_XHCI_SLOTS && x->slots[slot].ep_running[3];
    pthread_mutex_unlock(&x->mu);
    return active;
}

void hv_winvm_input_times(uint64_t stats[4]) {
    HvXhci *x=board.usb;
    if (!x) return;
    pthread_mutex_lock(&x->mu);
    stats[0]=x->mouse_delivered;stats[1]=x->hid_samples;
    stats[2]=x->hid_delay_us;stats[3]=x->hid_over_8ms;
    pthread_mutex_unlock(&x->mu);
}

void hv_winvm_tablet(double x_norm, double y_norm, uint8_t buttons, int8_t wheel) {
    if (!board.usb) return;
    if (x_norm < 0.0) x_norm = 0.0;
    if (x_norm > 1.0) x_norm = 1.0;
    if (y_norm < 0.0) y_norm = 0.0;
    if (y_norm > 1.0) y_norm = 1.0;
    int ax = (int)(x_norm * 32767.0 + 0.5);
    int ay = (int)(y_norm * 32767.0 + 0.5);
    hv_xhci_tablet(board.usb, ax, ay, buttons, wheel);
}

void hv_winvm_send_ctrl_alt_del(void) {
    if (!board.usb) return;
    /* Left Ctrl (0xe0), Left Alt (0xe2), Delete (0x4c) */
    hv_xhci_key(board.usb, 0xe0, 1);
    hv_xhci_key(board.usb, 0xe2, 1);
    hv_xhci_key(board.usb, 0x4c, 1);
    hv_xhci_key(board.usb, 0x4c, 0);
    hv_xhci_key(board.usb, 0xe2, 0);
    hv_xhci_key(board.usb, 0xe0, 0);
}

void hv_winvm_gamepad(const HvGamepadState *state) {
    if (board.usb) hv_xhci_gamepad(board.usb, state);
}

uint64_t hv_winvm_touch_reports(void) {
    HvXhci *x = board.usb;
    if (!x) return 0;
    pthread_mutex_lock(&x->mu);
    uint64_t count = x->tablet_delivered;
    pthread_mutex_unlock(&x->mu);
    return count;
}

void hv_winvm_usb_stats(int *kbd_ready, int *tab_ready, uint64_t *delivered) {
    HvXhci *x = board.usb;
    if (!x) {
        if (kbd_ready) *kbd_ready = 0;
        if (tab_ready) *tab_ready = 0;
        if (delivered) *delivered = 0;
        return;
    }
    pthread_mutex_lock(&x->mu);
    int ks = x->kbd_slot;
    int ts = x->tab_slot;
    if (kbd_ready) *kbd_ready = (ks >= 1 && ks <= HV_XHCI_SLOTS && x->slots[ks].ep_running[3]) ? 1 : 0;
    if (tab_ready) *tab_ready = (ts >= 1 && ts <= HV_XHCI_SLOTS && x->slots[ts].ep_running[3]) ? 1 : 0;
    if (delivered) *delivered = x->delivered;
    pthread_mutex_unlock(&x->mu);
}

void hv_winvm_engine_stats(uint64_t *jit_used_bytes, uint64_t *jit_cap_bytes,
                           uint64_t *jit_full_flushes, uint64_t *wfi_ticks,
                           uint64_t *bank_rotations, uint64_t *bank_retained) {
    if (jit_used_bytes) *jit_used_bytes = (uint64_t)hv_jit_total_used(&m) * 4ull;
    if (jit_cap_bytes) *jit_cap_bytes = (uint64_t)m.jit.capacity * 4ull;
    if (jit_full_flushes) *jit_full_flushes = __atomic_load_n(&m.stats.flush_full, __ATOMIC_RELAXED);
    if (wfi_ticks) *wfi_ticks = __atomic_load_n(&m.stats.wfi_ticks, __ATOMIC_RELAXED);
    if (bank_rotations) *bank_rotations = __atomic_load_n(&m.bank_rotations, __ATOMIC_RELAXED);
    if (bank_retained) *bank_retained = __atomic_load_n(&m.bank_retained, __ATOMIC_RELAXED);
}

void hv_winvm_profile(uint64_t totals[HV_PROF_COUNT]) {
    /* Sample each slot independently. No lock or cache-line sharing
       between the vCPUs is needed for these approximate session totals. */
    for (int k = 0; k < HV_PROF_COUNT; ++k) totals[k] = 0;
    for (int i = 0; i < ncpus; ++i)
        for (int k = 0; k < HV_PROF_COUNT; ++k)
            totals[k] += __atomic_load_n(&cpus[i].profile[k], __ATOMIC_RELAXED);
}

void hv_winvm_memory_io_profile(uint64_t totals[HV_PERF_COUNT]) {
    /* Device counters belong to the machine. Add each CPU's local work
       once, leaving the independent counters live across samples. */
    for (int k = 0; k < HV_PERF_COUNT; ++k)
        totals[k] = __atomic_load_n(&m.perf[k], __ATOMIC_RELAXED);
    for (int i = 0; i < ncpus; ++i)
        for (int k = 0; k < HV_PERF_COUNT; ++k)
            totals[k] += __atomic_load_n(&m.percpu[i].perf[k], __ATOMIC_RELAXED);
}
