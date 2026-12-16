/*
 * oneos-headless-composer3 (v2 Zero-Copy 120 Hz DMA-BUF Edition)
 *
 * - Registers `android.hardware.graphics.composer3.IComposer/default` ONLY inside
 *   the container's isolated binderfs servicemanager.
 * - NEVER opens /dev/dri/card0 or touches host HyperOS 3 display hardware.
 * - Exposes 1080x2392 @ 120/90/60 Hz configs matching charoite AMOLED.
 * - Requests GPU Client Composition (Mali-G57 SkiaGL) via ChangedCompositionTypes
 *   and forwards the live clientTarget DMA-BUF native_handle_t + acquireFenceFd
 *   zero-copy over /data/oneos_ipc/frame.sock (AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS)
 *   to host oneos-display-presenter.
 * - Supports <1s Standby/Resume: automatically reconnects and replays cached
 *   DMA-BUF slots whenever host oneos-display-presenter attaches.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_frame_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DESC_COMPOSER  "android.hardware.graphics.composer3.IComposer"
#define DESC_CLIENT    "android.hardware.graphics.composer3.IComposerClient"
#define DESC_CALLBACK  "android.hardware.graphics.composer3.IComposerCallback"
#define SERVICE_NAME   "android.hardware.graphics.composer3.IComposer/default"

#define TX_GET_INTERFACE_VERSION 0x00ffffffU
#define TX_GET_INTERFACE_HASH    0x00fffffeU

#define MAX_LAYERS 128

typedef binder_status_t (*fn_add_service)(AIBinder *binder, const char *instance);
typedef void (*fn_start_pool)(void);
typedef void (*fn_join_pool)(void);
typedef void (*fn_mark_vintf)(AIBinder *binder);

static fn_add_service p_add_service = NULL;
static fn_start_pool  p_start_pool  = NULL;
static fn_join_pool   p_join_pool   = NULL;
static fn_mark_vintf  p_mark_vintf  = NULL;

static AIBinder_Class *g_composer_class = NULL;
static AIBinder_Class *g_client_class   = NULL;
static AIBinder_Class *g_callback_class = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_next_layer_id = 1;
static int32_t g_active_config = 0; /* Locked single config matching ONEOS_REFRESH_HZ */
static int32_t g_vsync_period_ns = 8333333; /* Default 120.00 Hz */
static AIBinder *g_callback_binder = NULL;
static volatile bool g_vsync_enabled = false;
static pthread_mutex_t g_vsync_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_vsync_cv = PTHREAD_COND_INITIALIZER;
static bool g_vsync_thread_started = false;

typedef struct {
    bool    active;
    int64_t id;
    bool    client_accepted;
} LayerState;

typedef struct {
    bool     valid;
    uint32_t num_fds;
    int      fds[ONEOS_MAX_FDS];
    uint32_t num_ints;
    int32_t  ints[ONEOS_MAX_INTS];
} SlotCache;

static LayerState g_layers[MAX_LAYERS];
static SlotCache  g_slots[ONEOS_MAX_SLOTS];
static int32_t    g_last_slot = -1;
static int        g_sock_fd = -1;
static uint64_t   g_presented_frames = 0;
static const char *g_frame_sock_path = "/data/oneos_ipc/frame.sock";

static void write_no_exception(AParcel *out) {
    AParcel_writeInt32(out, 0); /* EX_NONE */
}

static void write_service_specific_error(AParcel *out, int32_t err, const char *msg) {
    AParcel_writeInt32(out, -8); /* EX_SERVICE_SPECIFIC */
    AParcel_writeString(out, msg, (int32_t)strlen(msg));
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, err);
}

static bool send_frame_msg(int sock, const OneosFrameMsg *msg, const int *fds, uint32_t num_fds) {
    struct iovec iov;
    iov.iov_base = (void *)msg;
    iov.iov_len  = sizeof(*msg);

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &iov;
    mh.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int) * ONEOS_MAX_FDS)];
    if (fds && num_fds > 0) {
        if (num_fds > ONEOS_MAX_FDS) num_fds = ONEOS_MAX_FDS;
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control    = cbuf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * num_fds);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(sizeof(int) * num_fds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * num_fds);
    }

    ssize_t n = sendmsg(sock, &mh, MSG_NOSIGNAL);
    return n == (ssize_t)sizeof(*msg);
}

static void disconnect_presenter_locked(void) {
    if (g_sock_fd >= 0) {
        close(g_sock_fd);
        g_sock_fd = -1;
    }
}

static void replay_slots_locked(void) {
    if (g_sock_fd < 0) return;
    for (int i = 0; i < ONEOS_MAX_SLOTS; i++) {
        if (!g_slots[i].valid) continue;
        OneosFrameMsg m;
        memset(&m, 0, sizeof(m));
        m.magic    = ONEOS_FRAME_MAGIC;
        m.type     = ONEOS_MSG_DEFINE_SLOT;
        m.slot     = i;
        m.width    = 1080;
        m.height   = 2392;
        m.stride   = 0;
        m.format   = 1;
        m.num_fds  = g_slots[i].num_fds;
        m.num_ints = g_slots[i].num_ints;
        if (m.num_ints > 0) {
            memcpy(m.ints, g_slots[i].ints, sizeof(int32_t) * m.num_ints);
        }
        if (!send_frame_msg(g_sock_fd, &m, g_slots[i].fds, g_slots[i].num_fds)) {
            disconnect_presenter_locked();
            return;
        }
    }
}

static bool ensure_presenter_connected_locked(void) {
    if (g_sock_fd >= 0) return true;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, g_frame_sock_path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    g_sock_fd = fd;
    fprintf(stderr, "[oneos-hc3] connected to presenter socket %s\n", g_frame_sock_path);
    fflush(stderr);
    replay_slots_locked();
    return g_sock_fd >= 0;
}

static void store_slot_locked(int32_t slot, const int *fds, uint32_t num_fds,
                              const int32_t *ints, uint32_t num_ints)
{
    if (slot < 0 || slot >= ONEOS_MAX_SLOTS) return;
    SlotCache *sc = &g_slots[slot];
    if (sc->valid) {
        for (uint32_t i = 0; i < sc->num_fds; i++) {
            if (sc->fds[i] >= 0) close(sc->fds[i]);
        }
    }
    memset(sc, 0, sizeof(*sc));
    sc->num_fds = (num_fds <= ONEOS_MAX_FDS) ? num_fds : ONEOS_MAX_FDS;
    for (uint32_t i = 0; i < sc->num_fds; i++) {
        sc->fds[i] = fds[i];
    }
    sc->num_ints = (num_ints <= ONEOS_MAX_INTS) ? num_ints : ONEOS_MAX_INTS;
    if (sc->num_ints > 0) {
        memcpy(sc->ints, ints, sizeof(int32_t) * sc->num_ints);
    }
    sc->valid = true;

    fprintf(stderr, "[oneos-hc3] cached clientTarget slot=%d num_fds=%u num_ints=%u\n",
            slot, sc->num_fds, sc->num_ints);
    fflush(stderr);

    if (g_sock_fd >= 0) {
        OneosFrameMsg m;
        memset(&m, 0, sizeof(m));
        m.magic    = ONEOS_FRAME_MAGIC;
        m.type     = ONEOS_MSG_DEFINE_SLOT;
        m.slot     = slot;
        m.width    = 1080;
        m.height   = 2392;
        m.stride   = 0;
        m.format   = 1;
        m.num_fds  = sc->num_fds;
        m.num_ints = sc->num_ints;
        if (m.num_ints > 0) {
            memcpy(m.ints, sc->ints, sizeof(int32_t) * m.num_ints);
        }
        if (!send_frame_msg(g_sock_fd, &m, sc->fds, sc->num_fds)) {
            disconnect_presenter_locked();
        }
    }
}

static int recv_present_ack(int sock, int timeout_ms) {
    struct pollfd pfd = { sock, POLLIN, 0 };
    if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLIN)) {
        return -1;
    }
    OneosFrameAck ack;
    struct iovec iov;
    iov.iov_base = &ack;
    iov.iov_len  = sizeof(ack);

    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov        = &iov;
    mh.msg_iovlen     = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC);
    int out_fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *src = (const int *)CMSG_DATA(cm);
            for (size_t i = 0; i < cnt; i++) {
                if (out_fd < 0) out_fd = src[i];
                else if (src[i] >= 0) close(src[i]);
            }
        }
    }
    if (n != (ssize_t)sizeof(ack) || ack.magic != ONEOS_FRAME_MAGIC || ack.type != ONEOS_MSG_PRESENT_ACK) {
        if (out_fd >= 0) close(out_fd);
        return -1;
    }
    return out_fd;
}

static int present_slot_locked(int32_t slot, int acq_fence_fd) {
    if (slot < 0 || slot >= ONEOS_MAX_SLOTS || !g_slots[slot].valid) {
        if (acq_fence_fd >= 0) close(acq_fence_fd);
        return -1;
    }
    g_last_slot = slot;
    g_presented_frames++;
    int pres_fence = -1;
    if (ensure_presenter_connected_locked()) {
        OneosFrameMsg m;
        memset(&m, 0, sizeof(m));
        m.magic   = ONEOS_FRAME_MAGIC;
        m.type    = ONEOS_MSG_PRESENT;
        m.slot    = slot;
        m.width   = 1080;
        m.height  = 2392;
        m.format  = 1;
        m.num_fds = (acq_fence_fd >= 0) ? 1U : 0U;
        if (!send_frame_msg(g_sock_fd, &m, (acq_fence_fd >= 0) ? &acq_fence_fd : NULL, m.num_fds)) {
            disconnect_presenter_locked();
        } else {
            /* Receive hardware presentFence from host ASurfaceTransaction_setOnComplete (prevents buffer overwrite!) */
            pres_fence = recv_present_ack(g_sock_fd, 30);
        }
    }
    if (g_presented_frames <= 8) {
        fprintf(stderr, "[oneos-hc3] present frame=%" PRIu64 " slot=%d acq_fence=%d pres_fence=%d\n",
                g_presented_frames, slot, acq_fence_fd, pres_fence);
        fflush(stderr);
    }
    if (acq_fence_fd >= 0) close(acq_fence_fd);
    return pres_fence;
}

static void track_layer_locked(int64_t id) {
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].active && g_layers[i].id == id) return;
    }
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (!g_layers[i].active) {
            g_layers[i].active = true;
            g_layers[i].id = id;
            g_layers[i].client_accepted = false;
            return;
        }
    }
}

static void untrack_layer_locked(int64_t id) {
    for (int i = 0; i < MAX_LAYERS; i++) {
        if (g_layers[i].active && g_layers[i].id == id) {
            g_layers[i].active = false;
            return;
        }
    }
}

static void skip_nullable_parcelable(const AParcel *in) {
    int32_t present = 0;
    if (AParcel_readInt32(in, &present) != STATUS_OK || present == 0) return;
    int32_t start = AParcel_getDataPosition(in);
    int32_t size = 0;
    if (AParcel_readInt32(in, &size) == STATUS_OK && size >= 4) {
        AParcel_setDataPosition(in, start + size);
    }
}

static void parse_client_target_locked(const AParcel *in, bool *got_target,
                                       int32_t *out_slot, int *out_fence)
{
    int32_t ct_present = 0;
    if (AParcel_readInt32(in, &ct_present) != STATUS_OK || ct_present == 0) return;
    int32_t ct_start = AParcel_getDataPosition(in);
    int32_t ct_size = 0;
    if (AParcel_readInt32(in, &ct_size) != STATUS_OK || ct_size < 4) return;

    /* Field 1: Buffer buffer */
    int32_t buf_present = 0;
    if (AParcel_readInt32(in, &buf_present) == STATUS_OK && buf_present != 0) {
        int32_t buf_start = AParcel_getDataPosition(in);
        int32_t buf_size = 0;
        if (AParcel_readInt32(in, &buf_size) == STATUS_OK && buf_size >= 4) {
            int32_t slot = -1;
            if (AParcel_readInt32(in, &slot) == STATUS_OK) {
                *got_target = true;
                *out_slot = slot;

                /* Buffer.handle (@nullable NativeHandle) */
                int32_t nh_present = 0;
                if (AParcel_readInt32(in, &nh_present) == STATUS_OK && nh_present != 0) {
                    int32_t nh_start = AParcel_getDataPosition(in);
                    int32_t nh_size = 0;
                    if (AParcel_readInt32(in, &nh_size) == STATUS_OK && nh_size >= 4) {
                        int32_t num_fds = 0;
                        int fds[ONEOS_MAX_FDS];
                        uint32_t kept_fds = 0;
                        if (AParcel_readInt32(in, &num_fds) == STATUS_OK && num_fds >= 0 && num_fds < 64) {
                            for (int32_t i = 0; i < num_fds; i++) {
                                int rfd = -1;
                                if (AParcel_readParcelFileDescriptor(in, &rfd) == STATUS_OK) {
                                    if (kept_fds < ONEOS_MAX_FDS) {
                                        fds[kept_fds++] = rfd;
                                    } else if (rfd >= 0) {
                                        close(rfd);
                                    }
                                }
                            }
                        }
                        int32_t num_ints = 0;
                        int32_t ints[ONEOS_MAX_INTS];
                        uint32_t kept_ints = 0;
                        if (AParcel_readInt32(in, &num_ints) == STATUS_OK && num_ints >= 0 && num_ints < 256) {
                            for (int32_t i = 0; i < num_ints; i++) {
                                int32_t v = 0;
                                if (AParcel_readInt32(in, &v) == STATUS_OK && kept_ints < ONEOS_MAX_INTS) {
                                    ints[kept_ints++] = v;
                                }
                            }
                        }
                        if (kept_fds > 0) {
                            store_slot_locked(slot, fds, kept_fds, ints, kept_ints);
                        }
                        AParcel_setDataPosition(in, nh_start + nh_size);
                    }
                }

                /* Buffer.fence (ParcelFileDescriptor) */
                int fence_fd = -1;
                if (AParcel_readParcelFileDescriptor(in, &fence_fd) == STATUS_OK && fence_fd >= 0) {
                    if (*out_fence >= 0) close(*out_fence);
                    *out_fence = fence_fd;
                }
            }
            AParcel_setDataPosition(in, buf_start + buf_size);
        }
    }
    AParcel_setDataPosition(in, ct_start + ct_size);
}

static void write_changed_composition_types(AParcel *out, int64_t display,
                                            const int64_t *layer_ids, int n_layers)
{
    AParcel_writeInt32(out, 1); /* non-null CommandResultPayload */
    AParcel_writeInt32(out, 1); /* union tag = changedCompositionTypes (1) */
    AParcel_writeInt32(out, 1); /* non-null ChangedCompositionTypes */
    int32_t c_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt64(out, display);
    AParcel_writeInt32(out, n_layers);
    for (int i = 0; i < n_layers; i++) {
        AParcel_writeInt32(out, 1); /* non-null ChangedCompositionLayer */
        int32_t l_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt64(out, layer_ids[i]);
        AParcel_writeInt32(out, 1); /* Composition::CLIENT (1) */
        int32_t l_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, l_start);
        AParcel_writeInt32(out, l_end - l_start);
        AParcel_setDataPosition(out, l_end);
    }
    int32_t c_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, c_start);
    AParcel_writeInt32(out, c_end - c_start);
    AParcel_setDataPosition(out, c_end);
}

static void write_present_fence(AParcel *out, int64_t display, int fence_fd) {
    AParcel_writeInt32(out, 1); /* non-null CommandResultPayload */
    AParcel_writeInt32(out, 3); /* union tag = presentFence (3) */
    AParcel_writeInt32(out, 1); /* non-null PresentFence */
    int32_t pf_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt64(out, display);
    AParcel_writeParcelFileDescriptor(out, fence_fd);
    int32_t pf_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, pf_start);
    AParcel_writeInt32(out, pf_end - pf_start);
    AParcel_setDataPosition(out, pf_end);
}

static void write_present_or_validate(AParcel *out, int64_t display, int32_t result) {
    AParcel_writeInt32(out, 1); /* non-null CommandResultPayload */
    AParcel_writeInt32(out, 5); /* union tag = presentOrValidateResult (5) */
    AParcel_writeInt32(out, 1); /* non-null PresentOrValidate */
    int32_t pv_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt64(out, display);
    AParcel_writeInt32(out, result); /* 0 = Validated, 1 = Presented */
    int32_t pv_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, pv_start);
    AParcel_writeInt32(out, pv_end - pv_start);
    AParcel_setDataPosition(out, pv_end);
}

static void *vsync_thread_fn(void *arg) {
    (void)arg;
    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);
    for (;;) {
        pthread_mutex_lock(&g_vsync_mu);
        while (!g_vsync_enabled || !g_callback_binder) {
            pthread_cond_wait(&g_vsync_cv, &g_vsync_mu);
            clock_gettime(CLOCK_MONOTONIC, &next_ts);
        }
        AIBinder *cb = g_callback_binder;
        AIBinder_incStrong(cb);
        int32_t period = g_vsync_period_ns;
        pthread_mutex_unlock(&g_vsync_mu);

        next_ts.tv_nsec += period;
        if (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_sec += next_ts.tv_nsec / 1000000000L;
            next_ts.tv_nsec %= 1000000000L;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, NULL);

        if (g_vsync_enabled) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
            AParcel *in = NULL;
            AParcel *out = NULL;
            if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
                AParcel_writeInt64(in, 0);
                AParcel_writeInt64(in, now_ns);
                AParcel_writeInt32(in, period);
                /* IComposerCallback::onVsync = tx 4, FLAG_ONEWAY (1) */
                (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + 3, &in, &out, FLAG_ONEWAY);
                if (out) AParcel_delete(out);
            }
        }
        AIBinder_decStrong(cb);
    }
    return NULL;
}

static void send_hotplug_sync(AIBinder *cb) {
    if (!cb) return;
    bool ok = AIBinder_associateClass(cb, g_callback_class);
    fprintf(stderr, "[oneos-hc3] associateClass(IComposerCallback)=%d\n", (int)ok);
    AParcel *in = NULL;
    AParcel *out = NULL;
    binder_status_t st = AIBinder_prepareTransaction(cb, &in);
    if (st == STATUS_OK && in) {
        AParcel_writeInt64(in, 0);
        AParcel_writeBool(in, true);
        st = AIBinder_transact(cb, FIRST_CALL_TRANSACTION + 0, &in, &out, 0);
        fprintf(stderr, "[oneos-hc3] onHotplug(0, true) transact status=%d\n", (int)st);
        if (out) AParcel_delete(out);
    }
    fflush(stderr);
}

static void *dummy_onCreate(void *args) { return args; }
static void dummy_onDestroy(void *userData) { (void)userData; }
static binder_status_t dummy_onTransact(
    AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TRANSACTION;
}

static binder_status_t client_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    if (code == TX_GET_INTERFACE_VERSION) {
        write_no_exception(out);
        AParcel_writeInt32(out, 1); /* Composer3 V1 */
        return STATUS_OK;
    }
    if (code == TX_GET_INTERFACE_HASH) {
        const char *hash = "6e0e98f955d0bf3e7502a30fac0465e56cc98e75";
        write_no_exception(out);
        AParcel_writeString(out, hash, (int32_t)strlen(hash));
        return STATUS_OK;
    }

    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    switch (method) {
        case 1: { /* createLayer(long display, int bufferSlotCount) -> long */
            pthread_mutex_lock(&g_lock);
            int64_t id = g_next_layer_id++;
            track_layer_locked(id);
            pthread_mutex_unlock(&g_lock);
            write_no_exception(out);
            AParcel_writeInt64(out, id);
            return STATUS_OK;
        }
        case 3: { /* destroyLayer(long display, long layer) */
            int64_t disp = 0, lid = 0;
            AParcel_readInt64(in, &disp);
            AParcel_readInt64(in, &lid);
            pthread_mutex_lock(&g_lock);
            untrack_layer_locked(lid);
            pthread_mutex_unlock(&g_lock);
            write_no_exception(out);
            return STATUS_OK;
        }
        case 28: { /* setActiveConfig(long display, int config) */
            int64_t disp = 0;
            int32_t cfg = 0;
            AParcel_readInt64(in, &disp);
            AParcel_readInt32(in, &cfg);
            g_active_config = 0; /* Locked to requested refresh rate */
            write_no_exception(out);
            return STATUS_OK;
        }
        case 40: { /* setVsyncEnabled(long display, bool enabled) */
            int64_t disp = 0;
            bool en = false;
            AParcel_readInt64(in, &disp);
            AParcel_readBool(in, &en);
            pthread_mutex_lock(&g_vsync_mu);
            g_vsync_enabled = en;
            if (en) pthread_cond_signal(&g_vsync_cv);
            pthread_mutex_unlock(&g_vsync_mu);
            write_no_exception(out);
            return STATUS_OK;
        }
        case 4:  /* destroyVirtualDisplay */
        case 30: /* setBootDisplayConfig */
        case 31: /* clearBootDisplayConfig */
        case 33: /* setAutoLowLatencyMode */
        case 34: /* setClientTargetSlotCount */
        case 35: /* setColorMode */
        case 36: /* setContentType */
        case 37: /* setDisplayedContentSamplingEnabled */
        case 38: /* setPowerMode */
        case 39: /* setReadbackBuffer */
        case 41: /* setIdleTimerEnabled */
        case 45: /* setRefreshRateChangedCallbackDebugEnabled */
            write_no_exception(out);
            return STATUS_OK;

        case 5: { /* executeCommands(DisplayCommand[]) -> CommandResultPayload[] */
            int32_t cmd_count = 0;
            bool do_validate = false;
            bool do_accept = false;
            bool do_present = false;
            bool do_pov = false;
            bool got_target = false;
            int32_t target_slot = -1;
            int target_fence = -1;
            int64_t target_disp = 0;

            pthread_mutex_lock(&g_lock);
            if (AParcel_readInt32(in, &cmd_count) == STATUS_OK && cmd_count > 0 && cmd_count < 16) {
                for (int32_t c = 0; c < cmd_count; c++) {
                    int32_t present = 0;
                    if (AParcel_readInt32(in, &present) != STATUS_OK || present == 0) continue;
                    int32_t cmd_start = AParcel_getDataPosition(in);
                    int32_t cmd_size = 0;
                    if (AParcel_readInt32(in, &cmd_size) != STATUS_OK || cmd_size < 4) break;

                    int64_t disp = 0;
                    (void)AParcel_readInt64(in, &disp);
                    target_disp = disp;

                    /* Field 2: LayerCommand[] layers */
                    int32_t l_cnt = 0;
                    if (AParcel_readInt32(in, &l_cnt) == STATUS_OK && l_cnt > 0 && l_cnt < 256) {
                        for (int32_t i = 0; i < l_cnt; i++) {
                            int32_t lp = 0;
                            if (AParcel_readInt32(in, &lp) != STATUS_OK || lp == 0) continue;
                            int32_t ls = AParcel_getDataPosition(in);
                            int32_t lsz = 0;
                            if (AParcel_readInt32(in, &lsz) == STATUS_OK && lsz >= 4) {
                                int64_t lid = 0;
                                if (AParcel_readInt64(in, &lid) == STATUS_OK) {
                                    track_layer_locked(lid);
                                }
                                AParcel_setDataPosition(in, ls + lsz);
                            }
                        }
                    }

                    /* Field 3: @nullable float[] colorTransformMatrix */
                    int32_t f_cnt = 0;
                    if (AParcel_readInt32(in, &f_cnt) == STATUS_OK && f_cnt > 0 && f_cnt < 64) {
                        for (int32_t i = 0; i < f_cnt; i++) {
                            float fv = 0.0f;
                            (void)AParcel_readFloat(in, &fv);
                        }
                    }

                    /* Field 4: @nullable DisplayBrightness brightness */
                    skip_nullable_parcelable(in);

                    /* Field 5: @nullable ClientTarget clientTarget */
                    parse_client_target_locked(in, &got_target, &target_slot, &target_fence);

                    /* Field 6: @nullable Buffer virtualDisplayOutputBuffer */
                    skip_nullable_parcelable(in);

                    /* Field 7: @nullable ClockMonotonicTimestamp expectedPresentTime */
                    skip_nullable_parcelable(in);

                    /* Fields 8..11: validateDisplay, acceptDisplayChanges, presentDisplay, presentOrValidateDisplay */
                    bool v = false, a = false, p = false, pov = false;
                    (void)AParcel_readBool(in, &v);
                    (void)AParcel_readBool(in, &a);
                    (void)AParcel_readBool(in, &p);
                    (void)AParcel_readBool(in, &pov);
                    if (v) do_validate = true;
                    if (a) do_accept = true;
                    if (p) do_present = true;
                    if (pov) do_pov = true;

                    AParcel_setDataPosition(in, cmd_start + cmd_size);
                }
            }

            (void)do_accept;
            /* ALWAYS request GPU Client Composition for ALL active layers on validate/presentOrValidate
             * so SurfaceFlinger composites every layer (wallpaper, Launcher3, apps, dialogs, bars)
             * into clientTarget on every frame with Mali-G57 GPU! */
            int64_t all_layers[MAX_LAYERS];
            int n_all_layers = 0;
            for (int i = 0; i < MAX_LAYERS; i++) {
                if (g_layers[i].active) {
                    all_layers[n_all_layers++] = g_layers[i].id;
                }
            }

            bool send_changed = (do_validate || do_pov) && (n_all_layers > 0);
            bool pov_validated = do_pov && (send_changed || !got_target);
            bool do_actual_present = do_present || (do_pov && !pov_validated);

            int pres_fence = -1;
            if (do_actual_present) {
                int32_t pslot = got_target ? target_slot : g_last_slot;
                pres_fence = present_slot_locked(pslot, target_fence);
                target_fence = -1;
            } else if (target_fence >= 0) {
                close(target_fence);
                target_fence = -1;
            }
            pthread_mutex_unlock(&g_lock);

            write_no_exception(out);
            int32_t res_count = (send_changed ? 1 : 0) + (do_pov ? 1 : 0) + (pres_fence >= 0 ? 1 : 0);
            AParcel_writeInt32(out, res_count);
            if (send_changed) {
                write_changed_composition_types(out, target_disp, all_layers, n_all_layers);
            }
            if (do_pov) {
                write_present_or_validate(out, target_disp, pov_validated ? 0 /* Validated */ : 1 /* Presented */);
            }
            if (pres_fence >= 0) {
                write_present_fence(out, target_disp, pres_fence);
                close(pres_fence);
            }
            return STATUS_OK;
        }
        case 6:  /* getActiveConfig -> int */
        case 32: /* getPreferredBootDisplayConfig -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, g_active_config);
            return STATUS_OK;

        case 7: { /* getColorModes -> ColorMode[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0); /* ColorMode::NATIVE */
            return STATUS_OK;
        }
        case 9: { /* getDisplayAttribute(long display, int config, DisplayAttribute attr) -> int */
            int64_t disp = 0;
            int32_t cfg = 0, attr = 0;
            AParcel_readInt64(in, &disp);
            AParcel_readInt32(in, &cfg);
            AParcel_readInt32(in, &attr);
            if (cfg < 0 || cfg >= 3) cfg = 0;
            int32_t val = 0;
            switch (attr) {
                case 1: val = 1080; break;                  /* WIDTH */
                case 2: val = 2392; break;                  /* HEIGHT */
                case 3: val = g_vsync_period_ns; break;     /* VSYNC_PERIOD (locked 120/90/60 Hz) */
                case 4: val = 450000; break;                /* DPI_X (450 * 1000) */
                case 5: val = 450000; break;                /* DPI_Y (450 * 1000) */
                case 6: val = 0; break;                     /* CONFIG_GROUP */
                default:
                    write_service_specific_error(out, 4 /* EX_BAD_PARAMETER */, "bad attr");
                    return STATUS_OK;
            }
            write_no_exception(out);
            AParcel_writeInt32(out, val);
            return STATUS_OK;
        }
        case 10: /* getDisplayCapabilities -> DisplayCapability[] */
        case 21: /* getPerFrameMetadataKeys -> PerFrameMetadataKey[] */
        case 25: /* getSupportedContentTypes -> ContentType[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;

        case 11: { /* getDisplayConfigs -> int[] (single locked config 0 at requested Hz!) */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case 12: /* getDisplayConnectionType -> INTERNAL (0) */
        case 18: /* getDisplayPhysicalOrientation -> NONE (0) */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;

        case 13: /* getDisplayIdentificationData -> EX_UNSUPPORTED (8) */
            write_service_specific_error(out, 8, "unsupported");
            return STATUS_OK;

        case 14: { /* getDisplayName -> String */
            const char *name = "ErvinOS-AMOLED-120Hz";
            write_no_exception(out);
            AParcel_writeString(out, name, (int32_t)strlen(name));
            return STATUS_OK;
        }
        case 15: /* getDisplayVsyncPeriod -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, g_vsync_period_ns);
            return STATUS_OK;

        case 19: { /* getHdrCapabilities */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            int32_t start_pos = AParcel_getDataPosition(out);
            AParcel_writeInt32(out, 0);
            AParcel_writeInt32(out, 0);
            AParcel_writeFloat(out, 500.0f);
            AParcel_writeFloat(out, 500.0f);
            AParcel_writeFloat(out, 0.0f);
            int32_t end_pos = AParcel_getDataPosition(out);
            AParcel_setDataPosition(out, start_pos);
            AParcel_writeInt32(out, end_pos - start_pos);
            AParcel_setDataPosition(out, end_pos);
            return STATUS_OK;
        }
        case 20: /* getMaxVirtualDisplayCount -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            return STATUS_OK;

        case 24: { /* getRenderIntents -> RenderIntent[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case 26: /* getDisplayDecorationSupport -> null */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;

        case 27: { /* registerCallback(IComposerCallback) */
            AIBinder *cb = NULL;
            AParcel_readStrongBinder(in, &cb);
            fprintf(stderr, "[oneos-hc3] registerCallback(cb=%p)\n", (void *)cb);
            if (cb) {
                send_hotplug_sync(cb);
                pthread_mutex_lock(&g_vsync_mu);
                if (g_callback_binder) AIBinder_decStrong(g_callback_binder);
                g_callback_binder = cb; /* keep strong ref for 120Hz onVsync thread */
                if (!g_vsync_thread_started) {
                    pthread_t vt;
                    if (pthread_create(&vt, NULL, vsync_thread_fn, NULL) == 0) {
                        pthread_detach(vt);
                        g_vsync_thread_started = true;
                    }
                }
                pthread_cond_signal(&g_vsync_cv);
                pthread_mutex_unlock(&g_vsync_mu);
            }
            write_no_exception(out);
            return STATUS_OK;
        }
        default:
            write_service_specific_error(out, 8 /* EX_UNSUPPORTED */, "unsupported");
            return STATUS_OK;
    }
}

static binder_status_t composer_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == TX_GET_INTERFACE_VERSION) {
        write_no_exception(out);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == TX_GET_INTERFACE_HASH) {
        const char *hash = "6e0e98f955d0bf3e7502a30fac0465e56cc98e75";
        write_no_exception(out);
        AParcel_writeString(out, hash, (int32_t)strlen(hash));
        return STATUS_OK;
    }

    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 1) { /* createClient() */
        AIBinder *client = AIBinder_new(g_client_class, NULL);
        if (p_mark_vintf && client) p_mark_vintf(client);
        fprintf(stderr, "[oneos-hc3] createClient() -> %p (120/90/60Hz DMA-BUF v2)\n", (void *)client);
        fflush(stderr);
        write_no_exception(out);
        AParcel_writeStrongBinder(out, client);
        if (client) AIBinder_decStrong(client);
        return STATUS_OK;
    }
    if (method == 2) { /* getCapabilities() */
        write_no_exception(out);
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    return STATUS_UNKNOWN_TRANSACTION;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    const char *env_hz = getenv("ONEOS_REFRESH_HZ");
    if (env_hz) {
        int hz = atoi(env_hz);
        if (hz <= 60) g_vsync_period_ns = 16666666;
        else if (hz <= 90) g_vsync_period_ns = 11111111;
        else g_vsync_period_ns = 8333333; /* Locked 120.00 Hz */
    }

    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "[oneos-hc3] FATAL: dlopen(libbinder_ndk.so): %s\n", dlerror());
        return 1;
    }
    p_add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    p_start_pool  = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    p_join_pool   = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    p_mark_vintf  = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!p_add_service || !p_start_pool || !p_join_pool) return 2;

    g_composer_class = AIBinder_Class_define(DESC_COMPOSER, dummy_onCreate, dummy_onDestroy, composer_onTransact);
    g_client_class   = AIBinder_Class_define(DESC_CLIENT,   dummy_onCreate, dummy_onDestroy, client_onTransact);
    g_callback_class = AIBinder_Class_define(DESC_CALLBACK, dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!g_composer_class || !g_client_class || !g_callback_class) return 3;

    AIBinder *svc = AIBinder_new(g_composer_class, NULL);
    if (!svc) return 4;
    if (p_mark_vintf) p_mark_vintf(svc);

    p_start_pool();
    binder_status_t st = p_add_service(svc, SERVICE_NAME);
    fprintf(stderr, "[oneos-hc3] addService(%s) status=%d active_cfg=%d\n",
            SERVICE_NAME, (int)st, g_active_config);
    fflush(stderr);
    if (st != STATUS_OK) {
        AIBinder_decStrong(svc);
        return 5;
    }
    p_join_pool();
    AIBinder_decStrong(svc);
    return 0;
}
