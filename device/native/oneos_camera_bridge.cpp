/*
 * oneos_camera_bridge.cpp — Host-Safe Camera2 NDK Bridge for ErvinOS (charoite / MT6789)
 *
 * - Runs on host HyperOS 3 and accesses physical Back (id=0) & Front (id=1) cameras
 *   cleanly through Android's standard Camera2 NDK (libcamera2ndk.so + libmediandk.so).
 * - NEVER collides with host camerahalserver or MTK ISP (/dev/video*).
 * - Opens physical camera ONLY on-demand when guest Camera2 opens it, and immediately
 *   closes ACameraDevice on close, disconnect, SIGTERM, or Standby detach!
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_cam_proto.h"

#include <dlfcn.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_memfd_create
#define __NR_memfd_create 279
#endif

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static int create_memfd(const char *name, size_t size) {
    int fd = static_cast<int>(syscall(__NR_memfd_create, name, 1U /* MFD_CLOEXEC */));
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct BridgeCamera {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    ACameraManager *mgr;
    ACameraDevice  *dev;
    ACaptureSessionOutputContainer *out_container;
    ACaptureSessionOutput *yuv_out;
    ACaptureSessionOutput *jpeg_out;
    ACameraCaptureSession *session;
    ACaptureRequest *preview_req;
    ACaptureRequest *photo_req;
    ACameraOutputTarget *yuv_target;
    ACameraOutputTarget *jpeg_target;
    AImageReader *yuv_reader;
    AImageReader *jpeg_reader;
    ANativeWindow *yuv_win;
    ANativeWindow *jpeg_win;

    int      shm_fd;
    uint8_t *shm_ptr;
    int32_t  active_cam_id;
    uint32_t width;
    uint32_t height;
    uint64_t yuv_seq;
    int64_t  yuv_ts;
    uint32_t jpeg_size;
    uint64_t jpeg_seq;
    bool     is_open;
};

static BridgeCamera g_cam;

static void on_dev_disconnected(void *ctx, ACameraDevice *dev) {
    (void)ctx; (void)dev;
    fprintf(stderr, "[oneos-cam-bridge] physical camera disconnected\n");
    fflush(stderr);
}

static void on_dev_error(void *ctx, ACameraDevice *dev, int error) {
    (void)ctx; (void)dev;
    fprintf(stderr, "[oneos-cam-bridge] physical camera error=%d\n", error);
    fflush(stderr);
}

static void on_session_closed(void *ctx, ACameraCaptureSession *s) { (void)ctx; (void)s; }
static void on_session_ready(void *ctx, ACameraCaptureSession *s)  { (void)ctx; (void)s; }
static void on_session_active(void *ctx, ACameraCaptureSession *s) { (void)ctx; (void)s; }

static void on_yuv_available(void *ctx, AImageReader *reader) {
    BridgeCamera *bc = reinterpret_cast<BridgeCamera *>(ctx);
    AImage *img = nullptr;
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;

    int32_t w = 0, h = 0;
    AImage_getWidth(img, &w);
    AImage_getHeight(img, &h);
    int64_t ts = 0;
    AImage_getTimestamp(img, &ts);

    uint8_t *y_ptr = nullptr, *u_ptr = nullptr, *v_ptr = nullptr;
    int y_len = 0, u_len = 0, v_len = 0;
    int32_t y_rs = 0, u_rs = 0, v_rs = 0;
    int32_t u_ps = 1, v_ps = 1;

    if (AImage_getPlaneData(img, 0, &y_ptr, &y_len) == AMEDIA_OK &&
        AImage_getPlaneData(img, 1, &u_ptr, &u_len) == AMEDIA_OK &&
        AImage_getPlaneData(img, 2, &v_ptr, &v_len) == AMEDIA_OK &&
        w > 0 && h > 0 &&
        static_cast<uint32_t>(w) <= ONEOS_CAM_MAX_W &&
        static_cast<uint32_t>(h) <= ONEOS_CAM_MAX_H)
    {
        AImage_getPlaneRowStride(img, 0, &y_rs);
        AImage_getPlaneRowStride(img, 1, &u_rs);
        AImage_getPlaneRowStride(img, 2, &v_rs);
        AImage_getPlanePixelStride(img, 1, &u_ps);
        AImage_getPlanePixelStride(img, 2, &v_ps);

        pthread_mutex_lock(&bc->mu);
        if (bc->shm_ptr) {
            uint8_t *dst_y = bc->shm_ptr;
            uint32_t y_sz = static_cast<uint32_t>(w) * static_cast<uint32_t>(h);
            uint32_t cw = static_cast<uint32_t>(w) / 2U;
            uint32_t ch = static_cast<uint32_t>(h) / 2U;
            uint8_t *dst_u = dst_y + y_sz;
            uint8_t *dst_v = dst_u + (cw * ch);

            for (int32_t r = 0; r < h; r++) {
                memcpy(dst_y + r * w, y_ptr + r * y_rs, static_cast<size_t>(w));
            }
            for (uint32_t r = 0; r < ch; r++) {
                const uint8_t *su = u_ptr + r * static_cast<uint32_t>(u_rs);
                const uint8_t *sv = v_ptr + r * static_cast<uint32_t>(v_rs);
                uint8_t *du = dst_u + r * cw;
                uint8_t *dv = dst_v + r * cw;
                if (u_ps == 1 && v_ps == 1) {
                    memcpy(du, su, cw);
                    memcpy(dv, sv, cw);
                } else {
                    for (uint32_t c = 0; c < cw; c++) {
                        du[c] = su[c * static_cast<uint32_t>(u_ps)];
                        dv[c] = sv[c * static_cast<uint32_t>(v_ps)];
                    }
                }
            }
            bc->width   = static_cast<uint32_t>(w);
            bc->height  = static_cast<uint32_t>(h);
            bc->yuv_ts  = ts;
            bc->yuv_seq++;
            pthread_cond_broadcast(&bc->cv);
        }
        pthread_mutex_unlock(&bc->mu);
    }
    AImage_delete(img);
}

static void on_jpeg_available(void *ctx, AImageReader *reader) {
    BridgeCamera *bc = reinterpret_cast<BridgeCamera *>(ctx);
    AImage *img = nullptr;
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;

    uint8_t *j_ptr = nullptr;
    int j_len = 0;
    if (AImage_getPlaneData(img, 0, &j_ptr, &j_len) == AMEDIA_OK && j_ptr && j_len > 0) {
        uint32_t copy_len = (static_cast<uint32_t>(j_len) <= ONEOS_CAM_JPEG_MAX)
                                ? static_cast<uint32_t>(j_len)
                                : ONEOS_CAM_JPEG_MAX;
        pthread_mutex_lock(&bc->mu);
        if (bc->shm_ptr) {
            memcpy(bc->shm_ptr + ONEOS_CAM_JPEG_OFFSET, j_ptr, copy_len);
            bc->jpeg_size = copy_len;
            bc->jpeg_seq++;
            pthread_cond_broadcast(&bc->cv);
        }
        pthread_mutex_unlock(&bc->mu);
    }
    AImage_delete(img);
}

static void close_physical_camera(BridgeCamera *bc) {
    if (bc->session) {
        ACameraCaptureSession_stopRepeating(bc->session);
        ACameraCaptureSession_close(bc->session);
        bc->session = nullptr;
    }
    if (bc->preview_req) { ACaptureRequest_free(bc->preview_req); bc->preview_req = nullptr; }
    if (bc->photo_req)   { ACaptureRequest_free(bc->photo_req);   bc->photo_req = nullptr; }
    if (bc->yuv_target)  { ACameraOutputTarget_free(bc->yuv_target); bc->yuv_target = nullptr; }
    if (bc->jpeg_target) { ACameraOutputTarget_free(bc->jpeg_target); bc->jpeg_target = nullptr; }
    if (bc->out_container) { ACaptureSessionOutputContainer_free(bc->out_container); bc->out_container = nullptr; }
    if (bc->yuv_out)     { ACaptureSessionOutput_free(bc->yuv_out); bc->yuv_out = nullptr; }
    if (bc->jpeg_out)    { ACaptureSessionOutput_free(bc->jpeg_out); bc->jpeg_out = nullptr; }
    if (bc->dev)         { ACameraDevice_close(bc->dev); bc->dev = nullptr; }
    if (bc->yuv_reader)  { AImageReader_delete(bc->yuv_reader); bc->yuv_reader = nullptr; }
    if (bc->jpeg_reader) { AImageReader_delete(bc->jpeg_reader); bc->jpeg_reader = nullptr; }
    bc->yuv_win = nullptr;
    bc->jpeg_win = nullptr;
    bc->is_open = false;
    bc->active_cam_id = -1;
}

static int open_physical_camera(BridgeCamera *bc, int32_t cam_id, uint32_t req_w, uint32_t req_h) {
    if (bc->is_open && bc->active_cam_id == cam_id) return 0;
    close_physical_camera(bc);

    uint32_t w = (req_w >= 320 && req_w <= ONEOS_CAM_MAX_W) ? req_w : 640U;
    uint32_t h = (req_h >= 240 && req_h <= ONEOS_CAM_MAX_H) ? req_h : 480U;
    /* Snap to clean supported 16:9 or 4:3 Camera2 preview resolution */
    if (w >= 1280) { w = 1280; h = 720; }
    else { w = 640; h = 480; }

    char id_str[16];
    snprintf(id_str, sizeof(id_str), "%d", (cam_id == 1) ? 1 : 0);

    ACameraDevice_StateCallbacks dcb;
    memset(&dcb, 0, sizeof(dcb));
    dcb.context = bc;
    dcb.onDisconnected = on_dev_disconnected;
    dcb.onError = on_dev_error;

    camera_status_t st = ACameraManager_openCamera(bc->mgr, id_str, &dcb, &bc->dev);
    if (st != ACAMERA_OK || !bc->dev) {
        fprintf(stderr, "[oneos-cam-bridge] openCamera(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        return -1;
    }

    if (AImageReader_new(static_cast<int32_t>(w), static_cast<int32_t>(h), AIMAGE_FORMAT_YUV_420_888, 4, &bc->yuv_reader) != AMEDIA_OK ||
        AImageReader_new(static_cast<int32_t>(w), static_cast<int32_t>(h), AIMAGE_FORMAT_JPEG, 2, &bc->jpeg_reader) != AMEDIA_OK) {
        close_physical_camera(bc);
        return -2;
    }

    AImageReader_ImageListener yuv_l = { bc, on_yuv_available };
    AImageReader_ImageListener jpg_l = { bc, on_jpeg_available };
    AImageReader_setImageListener(bc->yuv_reader, &yuv_l);
    AImageReader_setImageListener(bc->jpeg_reader, &jpg_l);

    if (AImageReader_getWindow(bc->yuv_reader, &bc->yuv_win) != AMEDIA_OK ||
        AImageReader_getWindow(bc->jpeg_reader, &bc->jpeg_win) != AMEDIA_OK) {
        close_physical_camera(bc);
        return -3;
    }

    ACaptureSessionOutputContainer_create(&bc->out_container);
    ACaptureSessionOutput_create(bc->yuv_win, &bc->yuv_out);
    ACaptureSessionOutput_create(bc->jpeg_win, &bc->jpeg_out);
    ACaptureSessionOutputContainer_add(bc->out_container, bc->yuv_out);
    ACaptureSessionOutputContainer_add(bc->out_container, bc->jpeg_out);

    ACameraCaptureSession_stateCallbacks scb;
    memset(&scb, 0, sizeof(scb));
    scb.context = bc;
    scb.onClosed = on_session_closed;
    scb.onReady = on_session_ready;
    scb.onActive = on_session_active;

    st = ACameraDevice_createCaptureSession(bc->dev, bc->out_container, &scb, &bc->session);
    if (st != ACAMERA_OK || !bc->session) {
        fprintf(stderr, "[oneos-cam-bridge] createCaptureSession(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        close_physical_camera(bc);
        return -4;
    }

    if (ACameraDevice_createCaptureRequest(bc->dev, TEMPLATE_PREVIEW, &bc->preview_req) != ACAMERA_OK ||
        ACameraDevice_createCaptureRequest(bc->dev, TEMPLATE_STILL_CAPTURE, &bc->photo_req) != ACAMERA_OK) {
        close_physical_camera(bc);
        return -5;
    }

    ACameraOutputTarget_create(bc->yuv_win, &bc->yuv_target);
    ACameraOutputTarget_create(bc->jpeg_win, &bc->jpeg_target);
    ACaptureRequest_addTarget(bc->preview_req, bc->yuv_target);
    ACaptureRequest_addTarget(bc->photo_req, bc->jpeg_target);

    st = ACameraCaptureSession_setRepeatingRequest(bc->session, nullptr, 1, &bc->preview_req, nullptr);
    if (st != ACAMERA_OK) {
        fprintf(stderr, "[oneos-cam-bridge] setRepeatingRequest(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        close_physical_camera(bc);
        return -6;
    }

    bc->active_cam_id = cam_id;
    bc->width = w;
    bc->height = h;
    bc->yuv_seq = 0;
    bc->jpeg_seq = 0;
    bc->is_open = true;
    fprintf(stderr, "[oneos-cam-bridge] OPEN cam=%s (%ux%u YUV+JPEG) OK\n", id_str, w, h);
    fflush(stderr);
    return 0;
}

static bool send_cam_resp(int fd, const OneosCamResp *resp, int shm_fd_to_send) {
    struct iovec iov;
    iov.iov_base = const_cast<OneosCamResp *>(resp);
    iov.iov_len  = sizeof(*resp);

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &iov;
    mh.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    if (shm_fd_to_send >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control    = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &shm_fd_to_send, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(*resp));
}

int main(int argc, char **argv) {
    const char *sock_path = "/data/adb/oneos-mi/run/ipc/camera.sock";
    bool dry_run = false;
    bool probe_guest = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--dry-run") == 0) dry_run = true;
        else if (strcmp(argv[i], "--probe-guest") == 0) probe_guest = true;
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    /* CRITICAL: Native CLI binaries have no Zygote Binder pool; libcamera2ndk and
     * AImageReader require Binder worker threads to deliver onFrameAvailable & callbacks! */
    if (void *bh = dlopen("libbinder_ndk.so", RTLD_NOW)) {
        using fn_set_max = bool (*)(uint32_t);
        using fn_start   = void (*)();
        auto p_set = reinterpret_cast<fn_set_max>(dlsym(bh, "ABinderProcess_setThreadPoolMaxThreadCount"));
        auto p_st  = reinterpret_cast<fn_start>(dlsym(bh, "ABinderProcess_startThreadPool"));
        if (p_set) p_set(4);
        if (p_st) p_st();
    }

    memset(&g_cam, 0, sizeof(g_cam));
    pthread_mutex_init(&g_cam.mu, nullptr);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cam.cv, &cattr);
    pthread_condattr_destroy(&cattr);
    g_cam.active_cam_id = -1;
    g_cam.shm_fd = -1;

    g_cam.mgr = ACameraManager_create();
    if (!g_cam.mgr) {
        fprintf(stderr, "CAM_BRIDGE_ERR=mgr_null\n");
        return 1;
    }

    ACameraIdList *list = nullptr;
    int num_cams = 0;
    if (ACameraManager_getCameraIdList(g_cam.mgr, &list) == ACAMERA_OK && list) {
        num_cams = list->numCameras;
        ACameraManager_deleteCameraIdList(list);
    }

    printf("CAM_BRIDGE_READY cameras=%d sock=%s dry_run=%d\n", num_cams, sock_path, dry_run ? 1 : 0);
    fflush(stdout);
    if (dry_run) {
        ACameraManager_delete(g_cam.mgr);
        return (num_cams > 0) ? 0 : 2;
    }

    g_cam.shm_fd = create_memfd("oneos_cam_shm", ONEOS_CAM_SHM_SIZE);
    if (g_cam.shm_fd < 0) {
        ACameraManager_delete(g_cam.mgr);
        return 3;
    }
    g_cam.shm_ptr = reinterpret_cast<uint8_t *>(
        mmap(nullptr, ONEOS_CAM_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_cam.shm_fd, 0));
    if (g_cam.shm_ptr == MAP_FAILED) {
        close(g_cam.shm_fd);
        ACameraManager_delete(g_cam.mgr);
        return 4;
    }

    if (probe_guest) {
        int32_t rc = open_physical_camera(&g_cam, 0, 640, 480);
        printf("CAM_PROBE_OPEN rc=%d\n", rc);
        fflush(stdout);
        if (rc == 0) {
            for (int i = 0; i < 60; i++) {
                pthread_mutex_lock(&g_cam.mu);
                uint32_t seq = g_cam.yuv_seq;
                pthread_mutex_unlock(&g_cam.mu);
                if (seq >= 3) break;
                usleep(100000);
            }
            pthread_mutex_lock(&g_cam.mu);
            uint32_t seq = g_cam.yuv_seq;
            uint32_t w = g_cam.width, h = g_cam.height;
            uint64_t sum = 0;
            uint32_t pixels = (w > 0 && h > 0 && w * h <= ONEOS_CAM_YUV_MAX) ? (w * h) : 0;
            for (uint32_t p = 0; p < pixels; p++) sum += g_cam.shm_ptr[p];
            uint32_t avg_y = pixels ? static_cast<uint32_t>(sum / pixels) : 0;
            pthread_mutex_unlock(&g_cam.mu);
            printf("CAM_PROBE_RESULT=%s frames=%u w=%u h=%u avg_y=%u\n",
                   seq > 0 ? "OK" : "NO_FRAMES", seq, w, h, avg_y);
            fflush(stdout);
            close_physical_camera(&g_cam);
        }
        munmap(g_cam.shm_ptr, ONEOS_CAM_SHM_SIZE);
        close(g_cam.shm_fd);
        ACameraManager_delete(g_cam.mgr);
        return (rc == 0) ? 0 : 7;
    }

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (srv < 0) return 5;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return 6;
    }
    chmod(sock_path, 0666);

    int cli = -1;
    uint64_t last_sent_seq = 0;
    while (!g_stop) {
        if (cli < 0) {
            struct pollfd pfd = { srv, POLLIN, 0 };
            if (poll(&pfd, 1, 150) > 0 && (pfd.revents & POLLIN)) {
                cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
                last_sent_seq = 0;
            }
            continue;
        }
        struct pollfd pfd = { cli, POLLIN, 0 };
        int pr = poll(&pfd, 1, 150);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLHUP | POLLERR)) {
            close_physical_camera(&g_cam);
            close(cli);
            cli = -1;
            continue;
        }
        OneosCamReq req;
        ssize_t n = recv(cli, &req, sizeof(req), 0);
        if (n <= 0) {
            close_physical_camera(&g_cam);
            close(cli);
            cli = -1;
            continue;
        }
        if (n != static_cast<ssize_t>(sizeof(req)) || req.magic != ONEOS_CAM_MAGIC) continue;

        OneosCamResp resp;
        memset(&resp, 0, sizeof(resp));
        resp.magic = ONEOS_CAM_MAGIC;

        if (req.cmd == ONEOS_CAM_CMD_OPEN) {
            last_sent_seq = 0;
            resp.status = open_physical_camera(&g_cam, req.cam_id, req.width, req.height);
            resp.width  = g_cam.width;
            resp.height = g_cam.height;
            resp.y_size = g_cam.width * g_cam.height;
            resp.uv_size = (g_cam.width / 2U) * (g_cam.height / 2U);
            send_cam_resp(cli, &resp, (resp.status == 0) ? g_cam.shm_fd : -1);
        } else if (req.cmd == ONEOS_CAM_CMD_GRAB) {
            if (!g_cam.is_open) {
                last_sent_seq = 0;
                resp.status = open_physical_camera(&g_cam, req.cam_id, req.width, req.height);
            }
            if (g_cam.is_open) {
                pthread_mutex_lock(&g_cam.mu);
                if (g_cam.yuv_seq == 0 || g_cam.yuv_seq == last_sent_seq) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    long wait_ns = (g_cam.yuv_seq == 0) ? 1000000000L : 45000000L;
                    ts.tv_nsec += wait_ns;
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec += ts.tv_nsec / 1000000000L;
                        ts.tv_nsec %= 1000000000L;
                    }
                    pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &ts);
                }
                last_sent_seq = g_cam.yuv_seq;
                resp.status       = (g_cam.yuv_seq > 0) ? 0 : -11;
                resp.width        = g_cam.width;
                resp.height       = g_cam.height;
                resp.y_size       = g_cam.width * g_cam.height;
                resp.uv_size      = (g_cam.width / 2U) * (g_cam.height / 2U);
                resp.seq          = g_cam.yuv_seq;
                resp.timestamp_ns = g_cam.yuv_ts;
                pthread_mutex_unlock(&g_cam.mu);
            }
            send_cam_resp(cli, &resp, -1);
        } else if (req.cmd == ONEOS_CAM_CMD_PHOTO) {
            if (g_cam.is_open && g_cam.session && g_cam.photo_req) {
                pthread_mutex_lock(&g_cam.mu);
                uint64_t prev_jseq = g_cam.jpeg_seq;
                pthread_mutex_unlock(&g_cam.mu);
                ACameraCaptureSession_capture(g_cam.session, nullptr, 1, &g_cam.photo_req, nullptr);
                pthread_mutex_lock(&g_cam.mu);
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                ts.tv_sec += 2;
                while (g_cam.jpeg_seq == prev_jseq && !g_stop) {
                    if (pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &ts) == ETIMEDOUT) break;
                }
                resp.status       = (g_cam.jpeg_seq > prev_jseq) ? 0 : -12;
                resp.width        = g_cam.width;
                resp.height       = g_cam.height;
                resp.jpeg_size    = g_cam.jpeg_size;
                resp.seq          = g_cam.jpeg_seq;
                resp.timestamp_ns = g_cam.yuv_ts;
                pthread_mutex_unlock(&g_cam.mu);
            } else {
                resp.status = -13;
            }
            send_cam_resp(cli, &resp, -1);
        } else if (req.cmd == ONEOS_CAM_CMD_CLOSE) {
            close_physical_camera(&g_cam);
            resp.status = 0;
            send_cam_resp(cli, &resp, -1);
        }
    }

    close_physical_camera(&g_cam);
    if (cli >= 0) close(cli);
    close(srv);
    unlink(sock_path);
    munmap(g_cam.shm_ptr, ONEOS_CAM_SHM_SIZE);
    close(g_cam.shm_fd);
    ACameraManager_delete(g_cam.mgr);
    return 0;
}
