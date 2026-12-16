/*
 * oneos_display_presenter.cpp — Phase 2 Zero-Stop Fullscreen SurfaceControl Presenter
 *
 * Displays guest AOSP 16 frames (1080x2392 RGBA_8888) on top of host HyperOS 3
 * WITHOUT stopping host SurfaceFlinger, zygote, system_server, netd, or wificond.
 *
 * Modes:
 *   --frame-sock <path> : v2 Zero-Copy 60/90/120 Hz DMA-BUF over AF_UNIX SOCK_SEQPACKET
 *                         (receives Mali-G57 clientTarget native_handle_t via SCM_RIGHTS,
 *                         clones into host AHardwareBuffer via AHardwareBuffer_createFromHandle,
 *                         and presents directly via ASurfaceTransaction_setBuffer -> 0 CPU copies!)
 *   --frame-file <path> : v1 raw RGBA fallback (atomic rename from RAM tmpfs)
 *   --test-pattern      : animated dark-navy + emerald verification bar
 *   --dry-run           : verifies libgui symbols, GPU stride, and DMA-BUF clone without UI touch
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_frame_proto.h"

#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;

using fn_ahwb_create_from_handle = int (*)(
    const AHardwareBuffer_Desc *desc,
    const native_handle_t *handle,
    int32_t method, /* 2 = CLONE */
    AHardwareBuffer **outBuffer);

using fn_ahwb_get_native_handle = const native_handle_t *(*)(const AHardwareBuffer *buf);

using fn_stx_set_frame_rate = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    float frameRate,
    int8_t compatibility);

using fn_stx_set_frame_rate_strategy = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    float frameRate,
    int8_t compatibility,
    int8_t changeFrameRateStrategy);

using fn_stx_set_back_pressure = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    bool enableBackPressure);

using fn_binder_start_pool = void (*)();

/* Non-trivial ABI mirrors so ARM64 clang++ passes return sp<T> via x8 (sret)
 * and by-value LayerMetadata via indirect pointer in x7. */
struct SpRaw {
    void *ptr;
    SpRaw() : ptr(nullptr) {}
    SpRaw(const SpRaw &o) : ptr(o.ptr) {}
    ~SpRaw() {}
};

struct EmptyLayerMetadata {
    uint8_t raw[64];
    EmptyLayerMetadata() { memset(raw, 0, sizeof(raw)); }
    EmptyLayerMetadata(const EmptyLayerMetadata &o) { memcpy(raw, o.raw, sizeof(raw)); }
    ~EmptyLayerMetadata() {}
};

using fn_scc_get_default = SpRaw (*)();
using fn_str8_ctor = void (*)(void *self, const char *s);
using fn_str8_dtor = void (*)(void *self);
using fn_scc_create_surface = SpRaw (*)(
    void *scc,
    const void *str8_name,
    uint32_t w,
    uint32_t h,
    int32_t format,
    int32_t flags,
    const SpRaw *parent_sp_ibinder,
    EmptyLayerMetadata layer_metadata,
    uint32_t *out_transform_hint);

struct GuiSyms {
    void *libgui;
    void *libutils;
    void *libnw;
    void *libandroid;
    void *libbinder;
    fn_scc_get_default get_default;
    fn_scc_create_surface create_surface;
    fn_str8_ctor str8_ctor;
    fn_str8_dtor str8_dtor;
    fn_ahwb_create_from_handle ahwb_create_from_handle;
    fn_ahwb_get_native_handle ahwb_get_native_handle;
    fn_stx_set_frame_rate stx_set_frame_rate;
    fn_stx_set_frame_rate_strategy stx_set_frame_rate_strategy;
    fn_stx_set_back_pressure stx_set_back_pressure;
    fn_binder_start_pool binder_start_pool;
};

static bool load_gui_syms(GuiSyms *g) {
    memset(g, 0, sizeof(*g));
    g->libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    g->libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    g->libnw = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW);
    g->libandroid = dlopen("libandroid.so", RTLD_NOW);
    g->libbinder = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!g->libgui || !g->libutils) {
        fprintf(stderr, "PRESENTER_ERR=dlopen_failed gui=%p utils=%p err=%s\n",
                g->libgui, g->libutils, dlerror());
        return false;
    }
    g->get_default = reinterpret_cast<fn_scc_get_default>(
        dlsym(g->libgui, "_ZN7android21SurfaceComposerClient10getDefaultEv"));
    g->create_surface = reinterpret_cast<fn_scc_create_surface>(
        dlsym(g->libgui,
              "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEENS_3gui13LayerMetadataEPj"));
    g->str8_ctor = reinterpret_cast<fn_str8_ctor>(
        dlsym(g->libutils, "_ZN7android7String8C1EPKc"));
    g->str8_dtor = reinterpret_cast<fn_str8_dtor>(
        dlsym(g->libutils, "_ZN7android7String8D1Ev"));
    if (g->libnw) {
        g->ahwb_create_from_handle = reinterpret_cast<fn_ahwb_create_from_handle>(
            dlsym(g->libnw, "AHardwareBuffer_createFromHandle"));
        g->ahwb_get_native_handle = reinterpret_cast<fn_ahwb_get_native_handle>(
            dlsym(g->libnw, "AHardwareBuffer_getNativeHandle"));
    }
    if (g->libandroid) {
        g->stx_set_frame_rate = reinterpret_cast<fn_stx_set_frame_rate>(
            dlsym(g->libandroid, "ASurfaceTransaction_setFrameRate"));
        g->stx_set_frame_rate_strategy = reinterpret_cast<fn_stx_set_frame_rate_strategy>(
            dlsym(g->libandroid, "ASurfaceTransaction_setFrameRateWithChangeStrategy"));
        g->stx_set_back_pressure = reinterpret_cast<fn_stx_set_back_pressure>(
            dlsym(g->libandroid, "ASurfaceTransaction_setEnableBackPressure"));
    }
    if (g->libbinder) {
        g->binder_start_pool = reinterpret_cast<fn_binder_start_pool>(
            dlsym(g->libbinder, "ABinderProcess_startThreadPool"));
    }
    return g->get_default && g->create_surface && g->str8_ctor && g->str8_dtor;
}

static bool read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = reinterpret_cast<uint8_t *>(buf);
    size_t got = 0;
    while (got < n && !g_stop) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        got += static_cast<size_t>(r);
    }
    return got == n;
}

static void copy_rgba_to_ahwb(AHardwareBuffer *hb, const uint8_t *src, uint32_t w, uint32_t h) {
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    void *dst_ptr = nullptr;
    if (AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst_ptr) != 0 || !dst_ptr) {
        return;
    }
    uint8_t *dst = reinterpret_cast<uint8_t *>(dst_ptr);
    size_t row_bytes = static_cast<size_t>(w) * 4;
    size_t dst_stride_bytes = static_cast<size_t>(desc.stride) * 4;
    uint32_t rows = (h < desc.height) ? h : desc.height;
    if (row_bytes == dst_stride_bytes) {
        memcpy(dst, src, row_bytes * rows);
    } else {
        for (uint32_t y = 0; y < rows; y++) {
            memcpy(dst + y * dst_stride_bytes, src + y * row_bytes, row_bytes);
        }
    }
    AHardwareBuffer_unlock(hb, nullptr);
}

static void fill_test_pattern(uint8_t *buf, uint32_t w, uint32_t h, uint32_t tick) {
    uint32_t bar_y0 = h / 2 - 14;
    uint32_t bar_y1 = h / 2 + 14;
    uint32_t bar_x0 = w / 6;
    uint32_t bar_x1 = w - w / 6;
    uint32_t bar_w = bar_x1 - bar_x0;
    uint32_t fill_x = bar_x0 + ((tick * 48) % (bar_w > 0 ? bar_w : 1));

    for (uint32_t y = 0; y < h; y++) {
        uint8_t bg_r = 10;
        uint8_t bg_g = static_cast<uint8_t>(20 + (y * 28) / h);
        uint8_t bg_b = static_cast<uint8_t>(42 + (y * 54) / h);
        uint8_t *row = buf + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = bg_r, g = bg_g, b = bg_b;
            if (x < 16 || x >= w - 16 || y < 16 || y >= h - 16) {
                r = 34; g = 211; b = 153;
            } else if (y >= bar_y0 && y < bar_y1 && x >= bar_x0 && x < bar_x1) {
                if (x <= fill_x) {
                    r = 52; g = 211; b = 153;
                } else {
                    r = 30; g = 48; b = 74;
                }
            }
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = 255;
        }
    }
}

static int recv_frame_msg(int fd, OneosFrameMsg *msg, int *fds_out, uint32_t *num_fds_out) {
    struct iovec iov;
    iov.iov_base = msg;
    iov.iov_len  = sizeof(*msg);

    char cbuf[CMSG_SPACE(sizeof(int) * ONEOS_MAX_FDS)];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov        = &iov;
    mh.msg_iovlen     = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
    if (n <= 0) return static_cast<int>(n);
    if (n != static_cast<ssize_t>(sizeof(*msg))) return -2;

    uint32_t nf = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != nullptr; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *src = reinterpret_cast<const int *>(CMSG_DATA(cm));
            for (size_t i = 0; i < cnt; i++) {
                if (nf < ONEOS_MAX_FDS) {
                    fds_out[nf++] = src[i];
                } else if (src[i] >= 0) {
                    close(src[i]);
                }
            }
        }
    }
    *num_fds_out = nf;
    return 1;
}

struct PresentAckCtx {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    ASurfaceControl *sc;
    bool completed;
    int  refs;
    int  fence_fd;
};

static void ack_ctx_release(PresentAckCtx *ctx) {
    pthread_mutex_lock(&ctx->mu);
    ctx->refs--;
    bool do_free = (ctx->refs <= 0);
    int fd_to_close = do_free ? ctx->fence_fd : -1;
    if (do_free) ctx->fence_fd = -1;
    pthread_mutex_unlock(&ctx->mu);
    if (fd_to_close >= 0) close(fd_to_close);
    if (do_free) {
        pthread_cond_destroy(&ctx->cv);
        pthread_mutex_destroy(&ctx->mu);
        free(ctx);
    }
}

static void on_tx_complete(void *context, ASurfaceTransactionStats *stats) {
    PresentAckCtx *ctx = reinterpret_cast<PresentAckCtx *>(context);
    if (!ctx) return;
    int pf = stats ? ASurfaceTransactionStats_getPresentFenceFd(stats) : -1;
    int rf = (stats && ctx->sc) ? ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, ctx->sc) : -1;
    int chosen = (pf >= 0) ? pf : rf;
    if (pf >= 0 && rf >= 0) close(rf);

    pthread_mutex_lock(&ctx->mu);
    if (ctx->refs > 1) {
        ctx->fence_fd = chosen;
        chosen = -1;
    }
    ctx->completed = true;
    pthread_cond_signal(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);

    if (chosen >= 0) close(chosen);
    ack_ctx_release(ctx);
}

static bool send_present_ack(int fd, int32_t slot, int fence_fd) {
    OneosFrameAck ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic     = ONEOS_FRAME_MAGIC;
    ack.type      = ONEOS_MSG_PRESENT_ACK;
    ack.slot      = slot;
    ack.has_fence = (fence_fd >= 0) ? 1U : 0U;

    struct iovec iov;
    iov.iov_base = &ack;
    iov.iov_len  = sizeof(ack);

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &iov;
    mh.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    if (fence_fd >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control    = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fence_fd, sizeof(int));
    }
    ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
    return n == static_cast<ssize_t>(sizeof(ack));
}

static AHardwareBuffer *import_slot_dmabuf(const GuiSyms *gui, const OneosFrameMsg *m,
                                           const int *fds, uint32_t num_fds,
                                           uint32_t probed_stride)
{
    if (!gui->ahwb_create_from_handle || num_fds == 0) return nullptr;
    size_t nh_bytes = sizeof(native_handle_t) +
                      (static_cast<size_t>(num_fds) + static_cast<size_t>(m->num_ints)) * sizeof(int);
    native_handle_t *nh = reinterpret_cast<native_handle_t *>(calloc(1, nh_bytes));
    if (!nh) return nullptr;
    nh->version = static_cast<int>(sizeof(native_handle_t));
    nh->numFds  = static_cast<int>(num_fds);
    nh->numInts = static_cast<int>(m->num_ints);
    for (uint32_t i = 0; i < num_fds; i++) nh->data[i] = fds[i];
    for (uint32_t i = 0; i < m->num_ints && i < ONEOS_MAX_INTS; i++) nh->data[num_fds + i] = m->ints[i];

    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.width  = m->width ? m->width : 1080;
    desc.height = m->height ? m->height : 2392;
    desc.layers = 1;
    desc.format = m->format ? m->format : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    /* Match guest FramebufferSurface usage (0x1A00 = HW_FB|HW_COMPOSER|HW_RENDER) + GPU_SAMPLED_IMAGE */
    desc.usage  = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                  0x1000ULL /* GRALLOC_USAGE_HW_FB */;
    desc.stride = m->stride ? m->stride : probed_stride;

    AHardwareBuffer *out_hb = nullptr;
    int rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    if (rc != 0 || !out_hb) {
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    }
    if (rc != 0 || !out_hb) {
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
        rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    }
    free(nh);
    if (rc != 0 || !out_hb) {
        fprintf(stderr, "[oneos-presenter] import_slot_dmabuf(slot=%d, fds=%u, ints=%u, stride=%u) failed rc=%d\n",
                m->slot, num_fds, m->num_ints, desc.stride, rc);
        fflush(stderr);
        return nullptr;
    }
    return out_hb;
}

int main(int argc, char **argv) {
    uint32_t width = 1080;
    uint32_t height = 2392;
    float refresh_hz = 120.0f;
    const char *frame_sock = nullptr;
    const char *frame_file = nullptr;
    bool use_stdin = false;
    bool test_pattern = false;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = static_cast<uint32_t>(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = static_cast<uint32_t>(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--refresh-hz") == 0 && i + 1 < argc) {
            refresh_hz = static_cast<float>(atof(argv[++i]));
        } else if (strcmp(argv[i], "--frame-sock") == 0 && i + 1 < argc) {
            frame_sock = argv[++i];
        } else if (strcmp(argv[i], "--frame-file") == 0 && i + 1 < argc) {
            frame_file = argv[++i];
        } else if (strcmp(argv[i], "--stdin") == 0) {
            use_stdin = true;
        } else if (strcmp(argv[i], "--test-pattern") == 0) {
            test_pattern = true;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        }
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    GuiSyms gui;
    if (!load_gui_syms(&gui)) {
        fprintf(stderr, "PRESENTER_ERR=missing_gui_symbols\n");
        return 1;
    }

    /* Probe exact Mali-G57 GPU framebuffer stride + verify DMA-BUF clone on charoite */
    AHardwareBuffer_Desc gpu_desc;
    memset(&gpu_desc, 0, sizeof(gpu_desc));
    gpu_desc.width  = width;
    gpu_desc.height = height;
    gpu_desc.layers = 1;
    gpu_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    gpu_desc.usage  = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                      AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                      AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

    AHardwareBuffer *probe_hb = nullptr;
    uint32_t gpu_stride = width;
    bool dmabuf_clone_ok = false;
    if (AHardwareBuffer_allocate(&gpu_desc, &probe_hb) == 0 && probe_hb) {
        AHardwareBuffer_Desc actual;
        AHardwareBuffer_describe(probe_hb, &actual);
        gpu_stride = actual.stride;
        if (gui.ahwb_get_native_handle && gui.ahwb_create_from_handle) {
            const native_handle_t *nh = gui.ahwb_get_native_handle(probe_hb);
            AHardwareBuffer *cloned = nullptr;
            if (nh && gui.ahwb_create_from_handle(&actual, nh, 3 /* CLONE */, &cloned) == 0 && cloned) {
                dmabuf_clone_ok = true;
                AHardwareBuffer_release(cloned);
            }
        }
        AHardwareBuffer_release(probe_hb);
    }

    AHardwareBuffer_Desc cpu_desc;
    memset(&cpu_desc, 0, sizeof(cpu_desc));
    cpu_desc.width  = width;
    cpu_desc.height = height;
    cpu_desc.layers = 1;
    cpu_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    cpu_desc.usage  = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    AHardwareBuffer *bufs[2] = { nullptr, nullptr };
    if (AHardwareBuffer_allocate(&cpu_desc, &bufs[0]) != 0 ||
        AHardwareBuffer_allocate(&cpu_desc, &bufs[1]) != 0) {
        fprintf(stderr, "PRESENTER_ERR=ahwb_alloc_failed\n");
        return 2;
    }

    printf("PRESENTER_READY width=%u height=%u gpu_stride=%u dmabuf_clone=%s gui_syms=ok ahwb_double_buf=ok dry_run=%d\n",
           width, height, gpu_stride, dmabuf_clone_ok ? "ok" : "unavailable", dry_run ? 1 : 0);
    fflush(stdout);

    if (dry_run) {
        AHardwareBuffer_release(bufs[0]);
        AHardwareBuffer_release(bufs[1]);
        return 0;
    }

    SpRaw scc = gui.get_default();
    if (!scc.ptr) {
        fprintf(stderr, "PRESENTER_ERR=scc_get_default_null\n");
        AHardwareBuffer_release(bufs[0]);
        AHardwareBuffer_release(bufs[1]);
        return 3;
    }

    uint8_t str8_storage[32] = {0};
    gui.str8_ctor(str8_storage, "ErvinOS-Fullscreen");
    SpRaw null_parent;
    EmptyLayerMetadata empty_meta;
    SpRaw sc_sp = gui.create_surface(
        scc.ptr, str8_storage, width, height, 1 /* PIXEL_FORMAT_RGBA_8888 */,
        0x00040400, &null_parent, empty_meta, nullptr);
    gui.str8_dtor(str8_storage);

    ASurfaceControl *sc = reinterpret_cast<ASurfaceControl *>(sc_sp.ptr);
    if (!sc) {
        fprintf(stderr, "PRESENTER_ERR=create_surface_null\n");
        AHardwareBuffer_release(bufs[0]);
        AHardwareBuffer_release(bufs[1]);
        return 4;
    }

    if (gui.binder_start_pool) {
        gui.binder_start_pool();
    }

    ASurfaceTransaction *tx = ASurfaceTransaction_create();
    ASurfaceTransaction_setZOrder(tx, sc, 0x3fffffff);
    ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_setBufferTransparency(tx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    if (gui.stx_set_back_pressure) {
        gui.stx_set_back_pressure(tx, sc, true);
    }
    if (refresh_hz > 0.0f) {
        if (gui.stx_set_frame_rate_strategy) {
            /* FIXED_SOURCE (1) + CHANGE_FRAME_RATE_ALWAYS (1) locks host AMOLED at 120Hz */
            gui.stx_set_frame_rate_strategy(tx, sc, refresh_hz, 1, 1);
        } else if (gui.stx_set_frame_rate) {
            gui.stx_set_frame_rate(tx, sc, refresh_hz, 1);
        }
    }
    ASurfaceTransaction_apply(tx);
    ASurfaceTransaction_delete(tx);

    printf("PRESENTER_LIVE=1 mode=%s target_hz=%.0f\n",
           frame_sock ? "dmabuf-v2" : (frame_file ? "raw-v1" : (test_pattern ? "test" : "idle")),
           refresh_hz);
    fflush(stdout);

    uint64_t frames = 0;

    if (frame_sock && frame_sock[0]) {
        /* v2 Zero-Copy DMA-BUF server loop */
        unlink(frame_sock);
        int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (srv >= 0) {
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            strncpy(addr.sun_path, frame_sock, sizeof(addr.sun_path) - 1);
            if (bind(srv, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0 &&
                listen(srv, 4) == 0) {
                chmod(frame_sock, 0666);
                AHardwareBuffer *slot_hbs[ONEOS_MAX_SLOTS];
                memset(slot_hbs, 0, sizeof(slot_hbs));
                int cli = -1;

                while (!g_stop) {
                    if (cli < 0) {
                        struct pollfd pfd = { srv, POLLIN, 0 };
                        if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
                            cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
                            if (cli >= 0) {
                                printf("PRESENTER_DMABUF_CLIENT_CONNECTED=1\n");
                                fflush(stdout);
                            }
                        }
                        continue;
                    }
                    struct pollfd pfd = { cli, POLLIN, 0 };
                    int pr = poll(&pfd, 1, 100);
                    if (pr <= 0) continue;
                    if (pfd.revents & (POLLHUP | POLLERR)) {
                        close(cli);
                        cli = -1;
                        continue;
                    }
                    OneosFrameMsg m;
                    int fds[ONEOS_MAX_FDS];
                    uint32_t nf = 0;
                    int rr = recv_frame_msg(cli, &m, fds, &nf);
                    if (rr <= 0) {
                        close(cli);
                        cli = -1;
                        continue;
                    }
                    if (m.magic != ONEOS_FRAME_MAGIC || m.slot < 0 || m.slot >= ONEOS_MAX_SLOTS) {
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                        continue;
                    }
                    if (m.type == ONEOS_MSG_DEFINE_SLOT) {
                        AHardwareBuffer *hb = import_slot_dmabuf(&gui, &m, fds, nf, gpu_stride);
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                        if (hb) {
                            if (slot_hbs[m.slot]) AHardwareBuffer_release(slot_hbs[m.slot]);
                            slot_hbs[m.slot] = hb;
                            printf("PRESENTER_SLOT_READY slot=%d\n", m.slot);
                            fflush(stdout);
                        }
                    } else if (m.type == ONEOS_MSG_PRESENT) {
                        int fence = (nf > 0) ? fds[0] : -1;
                        for (uint32_t i = 1; i < nf; i++) close(fds[i]);
                        AHardwareBuffer *hb = slot_hbs[m.slot];
                        if (hb) {
                            PresentAckCtx *actx = reinterpret_cast<PresentAckCtx *>(calloc(1, sizeof(PresentAckCtx)));
                            if (actx) {
                                pthread_mutex_init(&actx->mu, nullptr);
                                pthread_condattr_t cattr;
                                pthread_condattr_init(&cattr);
                                pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
                                pthread_cond_init(&actx->cv, &cattr);
                                pthread_condattr_destroy(&cattr);
                                actx->sc = sc;
                                actx->completed = false;
                                actx->refs = 2; /* caller + on_tx_complete callback */
                                actx->fence_fd = -1;
                            }

                            ASurfaceTransaction *ftx = ASurfaceTransaction_create();
                            /* ASurfaceTransaction_setBuffer takes ownership of acquire fence when >= 0 */
                            ASurfaceTransaction_setBuffer(ftx, sc, hb, fence);
                            ASurfaceTransaction_setBufferTransparency(ftx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                            ASurfaceTransaction_setBufferDataSpace(ftx, sc, ADATASPACE_SRGB);
                            if (actx) {
                                ASurfaceTransaction_setOnComplete(ftx, actx, on_tx_complete);
                            }
                            ASurfaceTransaction_apply(ftx);
                            ASurfaceTransaction_delete(ftx);
                            frames++;

                            int out_fence = -1;
                            if (actx) {
                                struct timespec ts;
                                clock_gettime(CLOCK_MONOTONIC, &ts);
                                ts.tv_nsec += 25000000L; /* 25 ms max wait */
                                if (ts.tv_nsec >= 1000000000L) {
                                    ts.tv_sec += 1;
                                    ts.tv_nsec -= 1000000000L;
                                }
                                pthread_mutex_lock(&actx->mu);
                                while (!actx->completed && !g_stop) {
                                    if (pthread_cond_timedwait(&actx->cv, &actx->mu, &ts) == ETIMEDOUT) break;
                                }
                                out_fence = actx->fence_fd;
                                actx->fence_fd = -1;
                                pthread_mutex_unlock(&actx->mu);
                                ack_ctx_release(actx);
                            }
                            if (frames <= 5) {
                                printf("PRESENTER_SYNC frame=%llu slot=%d acq_fence=%d pres_fence=%d\n",
                                       static_cast<unsigned long long>(frames), m.slot, fence, out_fence);
                                fflush(stdout);
                            }
                            send_present_ack(cli, m.slot, out_fence);
                            if (out_fence >= 0) close(out_fence);
                        } else {
                            if (fence >= 0) close(fence);
                            send_present_ack(cli, m.slot, -1);
                        }
                    } else {
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                    }
                }
                if (cli >= 0) close(cli);
                for (int i = 0; i < ONEOS_MAX_SLOTS; i++) {
                    if (slot_hbs[i]) AHardwareBuffer_release(slot_hbs[i]);
                }
            }
            close(srv);
            unlink(frame_sock);
        }
    } else {
        /* v1 raw file / stdin / test-pattern fallback loop */
        size_t frame_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        uint8_t *raw = reinterpret_cast<uint8_t *>(calloc(1, frame_bytes));
        int cur_buf = 0;
        uint64_t last_mtime_ns = 0;
        uint64_t last_ino = 0;
        uint32_t tick = 0;

        while (!g_stop && raw) {
            bool updated = false;
            if (test_pattern) {
                fill_test_pattern(raw, width, height, tick++);
                updated = true;
                usleep(60000);
            } else if (use_stdin) {
                uint32_t hdr[4] = {0};
                if (!read_exact(STDIN_FILENO, hdr, sizeof(hdr))) break;
                size_t expect = static_cast<size_t>(hdr[0]) * static_cast<size_t>(hdr[1]) * 4;
                if (expect == frame_bytes && read_exact(STDIN_FILENO, raw, frame_bytes)) {
                    updated = true;
                } else {
                    break;
                }
            } else if (frame_file && frame_file[0]) {
                struct stat st;
                if (stat(frame_file, &st) == 0 && static_cast<size_t>(st.st_size) >= frame_bytes + 12) {
                    uint64_t mt = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                                  static_cast<uint64_t>(st.st_mtim.tv_nsec);
                    uint64_t ino = static_cast<uint64_t>(st.st_ino);
                    if (mt != last_mtime_ns || ino != last_ino) {
                        int fd = open(frame_file, O_RDONLY);
                        if (fd >= 0) {
                            size_t hdr_len = (static_cast<size_t>(st.st_size) >= frame_bytes + 16) ? 16 : 12;
                            uint32_t hdr[4] = {0};
                            if (read_exact(fd, hdr, hdr_len) &&
                                hdr[0] == width && hdr[1] == height &&
                                read_exact(fd, raw, frame_bytes)) {
                                last_mtime_ns = mt;
                                last_ino = ino;
                                updated = true;
                            }
                            close(fd);
                        }
                    }
                }
                if (!updated) usleep(25000);
            } else {
                usleep(100000);
            }

            if (updated) {
                AHardwareBuffer *hb = bufs[cur_buf];
                cur_buf ^= 1;
                copy_rgba_to_ahwb(hb, raw, width, height);
                ASurfaceTransaction *ftx = ASurfaceTransaction_create();
                ASurfaceTransaction_setBuffer(ftx, sc, hb, -1);
                ASurfaceTransaction_apply(ftx);
                ASurfaceTransaction_delete(ftx);
                frames++;
            }
        }
        free(raw);
    }

    ASurfaceTransaction *htx = ASurfaceTransaction_create();
    ASurfaceTransaction_setVisibility(htx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    ASurfaceTransaction_apply(htx);
    ASurfaceTransaction_delete(htx);
    ASurfaceControl_release(sc);
    AHardwareBuffer_release(bufs[0]);
    AHardwareBuffer_release(bufs[1]);

    printf("PRESENTER_EXITED=1 frames=%llu\n", static_cast<unsigned long long>(frames));
    fflush(stdout);
    return 0;
}
