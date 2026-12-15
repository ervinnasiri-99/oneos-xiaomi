/*
 * oneos_display_presenter.cpp — Phase 2 Zero-Stop Fullscreen SurfaceControl Presenter
 *
 * Displays guest AOSP 16 frames (1080x2392 RGBA_8888) on top of host HyperOS 3
 * WITHOUT stopping host SurfaceFlinger, zygote, system_server, netd, or wificond.
 *
 * - Uses official Android NDK APIs (<android/hardware_buffer.h> and
 *   <android/surface_control.h>) for double-buffered DMA-BUF frame presentation.
 * - Uses ARM64 AAPCS64-exact non-trivial struct wrappers (x8 sret for sp<T>,
 *   indirect by-value for LayerMetadata) when calling host libgui.so
 *   SurfaceComposerClient::getDefault() and createSurface().
 * - On SIGTERM/SIGINT (from oneos-watchdog Vol+&Vol- 3s or countdown timer),
 *   immediately hides & releases the SurfaceControl -> HyperOS 3 returns in < 16 ms.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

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
    fn_scc_get_default get_default;
    fn_scc_create_surface create_surface;
    fn_str8_ctor str8_ctor;
    fn_str8_dtor str8_dtor;
};

static bool load_gui_syms(GuiSyms *g) {
    memset(g, 0, sizeof(*g));
    g->libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    g->libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW);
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
    /* Material You dark navy gradient + emerald animated progress bar */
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
            /* Border frame */
            if (x < 16 || x >= w - 16 || y < 16 || y >= h - 16) {
                r = 34; g = 211; b = 153; /* emerald border */
            } else if (y >= bar_y0 && y < bar_y1 && x >= bar_x0 && x < bar_x1) {
                if (x <= fill_x) {
                    r = 52; g = 211; b = 153; /* bright emerald progress */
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

int main(int argc, char **argv) {
    uint32_t width = 1080;
    uint32_t height = 2392;
    const char *frame_file = nullptr;
    bool use_stdin = false;
    bool test_pattern = false;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = static_cast<uint32_t>(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = static_cast<uint32_t>(atoi(argv[++i]));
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

    GuiSyms gui;
    if (!load_gui_syms(&gui)) {
        fprintf(stderr, "PRESENTER_ERR=missing_gui_symbols\n");
        return 1;
    }

    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    AHardwareBuffer *bufs[2] = { nullptr, nullptr };
    if (AHardwareBuffer_allocate(&desc, &bufs[0]) != 0 ||
        AHardwareBuffer_allocate(&desc, &bufs[1]) != 0) {
        fprintf(stderr, "PRESENTER_ERR=ahwb_alloc_failed\n");
        return 2;
    }

    printf("PRESENTER_READY width=%u height=%u gui_syms=ok ahwb_double_buf=ok dry_run=%d\n",
           width, height, dry_run ? 1 : 0);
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
    gui.str8_ctor(str8_storage, "OneOS-Fullscreen");
    SpRaw null_parent;
    EmptyLayerMetadata empty_meta;
    /* flags = 0x00000400 (eOpaque) | 0x00040000 (eFXSurfaceBufferState) */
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

    size_t frame_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    uint8_t *raw = reinterpret_cast<uint8_t *>(calloc(1, frame_bytes));
    if (!raw) {
        ASurfaceControl_release(sc);
        AHardwareBuffer_release(bufs[0]);
        AHardwareBuffer_release(bufs[1]);
        return 5;
    }

    ASurfaceTransaction *tx = ASurfaceTransaction_create();
    ASurfaceTransaction_setZOrder(tx, sc, 0x3fffffff);
    ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_apply(tx);
    ASurfaceTransaction_delete(tx);

    printf("PRESENTER_LIVE=1\n");
    fflush(stdout);

    int cur_buf = 0;
    uint64_t last_mtime_ns = 0;
    uint64_t last_ino = 0;
    uint64_t frames = 0;
    uint32_t tick = 0;

    while (!g_stop) {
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

    ASurfaceTransaction *htx = ASurfaceTransaction_create();
    ASurfaceTransaction_setVisibility(htx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    ASurfaceTransaction_apply(htx);
    ASurfaceTransaction_delete(htx);
    ASurfaceControl_release(sc);
    free(raw);
    AHardwareBuffer_release(bufs[0]);
    AHardwareBuffer_release(bufs[1]);

    printf("PRESENTER_EXITED=1 frames=%llu\n", static_cast<unsigned long long>(frames));
    fflush(stdout);
    return 0;
}
