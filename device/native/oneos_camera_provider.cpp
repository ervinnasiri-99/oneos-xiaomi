/*
 * oneos_camera_provider.cpp — Guest AIDL ICameraProvider V3 HAL for ErvinOS
 *
 * - Registers `android.hardware.camera.provider.ICameraProvider/internal/0` ONLY inside
 *   the container's isolated binderfs servicemanager, driving real AOSP 16 /system/bin/cameraserver!
 * - Exposes BOTH physical charoite cameras:
 *     device@1.1/internal/0  (BACK  camera, LENS_FACING_BACK)
 *     device@1.1/internal/1  (FRONT camera, LENS_FACING_FRONT)
 * - Streams real live YUV_420_888 preview & JPEG photo frames from host `oneos-camera-bridge`
 *   (libcamera2ndk.so) over /data/oneos_ipc/camera.sock + shared memfd.
 * - ZERO MTK ISP conflict; physical camera is opened ONLY when guest Camera app opens it
 *   and released immediately on close or Standby!
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_cam_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/hardware_buffer.h>
#include <camera/NdkCameraMetadataTags.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DESC_PROVIDER "android.hardware.camera.provider.ICameraProvider"
#define DESC_DEVICE   "android.hardware.camera.device.ICameraDevice"
#define DESC_SESSION  "android.hardware.camera.device.ICameraDeviceSession"
#define DESC_CALLBACK "android.hardware.camera.device.ICameraDeviceCallback"
#define SERVICE_NAME  "android.hardware.camera.provider.ICameraProvider/internal/0"

#define HASH_PROVIDER "261437c3d7d6ad09d5560eee5196a28c0b27106e"
#define HASH_DEVICE   "ac7c7f74993871015f73daff1ea0c7f4d4f85ca7"

#define TX_GET_INTERFACE_VERSION 0x00ffffffU
#define TX_GET_INTERFACE_HASH    0x00fffffeU

#define HAL_PIXEL_FORMAT_RGBA_8888               1
#define HAL_PIXEL_FORMAT_BLOB                    0x21
#define HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED  0x22
#define HAL_PIXEL_FORMAT_YCbCr_420_888           0x23

#define MAX_STREAMS 8
#define MAX_CACHED_BUFS 32

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;

/* libbinder_ndk dynamic symbols */
using fn_add_service = binder_status_t (*)(AIBinder *, const char *);
using fn_start_pool  = void (*)();
using fn_join_pool   = void (*)();
using fn_mark_vintf  = void (*)(AIBinder *);

/* libnativewindow dynamic symbol */
using fn_ahwb_create_from_handle = int (*)(const AHardwareBuffer_Desc *, const native_handle_t *, int32_t, AHardwareBuffer **);

/* libcamera_metadata dynamic symbols */
struct camera_metadata;
using fn_alloc_meta = camera_metadata *(*)(size_t entry_cap, size_t data_cap);
using fn_add_meta   = int (*)(camera_metadata *dst, uint32_t tag, const void *data, size_t data_count);
using fn_sort_meta  = int (*)(camera_metadata *dst);
using fn_size_meta  = size_t (*)(const camera_metadata *m);
using fn_free_meta  = void (*)(camera_metadata *m);

static fn_add_service p_add_service = nullptr;
static fn_start_pool  p_start_pool  = nullptr;
static fn_join_pool   p_join_pool   = nullptr;
static fn_mark_vintf  p_mark_vintf  = nullptr;
static fn_ahwb_create_from_handle p_ahwb_from_handle = nullptr;

static fn_alloc_meta p_alloc_meta = nullptr;
static fn_add_meta   p_add_meta   = nullptr;
static fn_sort_meta  p_sort_meta  = nullptr;
static fn_size_meta  p_size_meta  = nullptr;
static fn_free_meta  p_free_meta  = nullptr;

static AIBinder_Class *g_provider_cls = nullptr;
static AIBinder_Class *g_device_cls   = nullptr;
static AIBinder_Class *g_session_cls  = nullptr;
static AIBinder_Class *g_callback_cls = nullptr;

static uint8_t *g_chars_blob[2] = { nullptr, nullptr };
static size_t   g_chars_size[2] = { 0, 0 };
static uint8_t *g_req_blob      = nullptr;
static size_t   g_req_size      = 0;

static const char *g_cam_sock_path = "/data/oneos_ipc/camera.sock";

static int64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

static void write_no_exception(AParcel *out) { AParcel_writeInt32(out, 0); }

static void write_empty_native_handle(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null NativeHandle */
    int32_t s = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0); /* fds.len = 0 */
    AParcel_writeInt32(out, 0); /* ints.len = 0 */
    int32_t e = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, s);
    AParcel_writeInt32(out, e - s);
    AParcel_setDataPosition(out, e);
}

static void write_camera_metadata_parcel(AParcel *out, const uint8_t *bytes, size_t len) {
    AParcel_writeInt32(out, 1); /* non-null CameraMetadata */
    int32_t s = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeByteArray(out, reinterpret_cast<const int8_t *>(bytes), static_cast<int32_t>(len));
    int32_t e = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, s);
    AParcel_writeInt32(out, e - s);
    AParcel_setDataPosition(out, e);
}

static void write_empty_mq_descriptor(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null MQDescriptor */
    int32_t s = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0); /* GrantorDescriptor[] len = 0 */
    write_empty_native_handle(out);
    AParcel_writeInt32(out, 1); /* quantum = 1 */
    AParcel_writeInt32(out, 0); /* flags = 0 */
    int32_t e = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, s);
    AParcel_writeInt32(out, e - s);
    AParcel_setDataPosition(out, e);
}

static bool build_characteristics(int cam_id, uint8_t **out_bytes, size_t *out_len) {
    if (!p_alloc_meta || !p_add_meta || !p_sort_meta || !p_size_meta) return false;
    camera_metadata *m = p_alloc_meta(128, 4096);
    if (!m) return false;

    uint8_t facing = (cam_id == 1) ? ACAMERA_LENS_FACING_FRONT : ACAMERA_LENS_FACING_BACK;
    int32_t orient = (cam_id == 1) ? 270 : 90;
    uint8_t hw_level = ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;
    uint8_t flash_avail = 0;
    uint8_t ts_src = ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    uint8_t crop_type = ACAMERA_SCALER_CROPPING_TYPE_CENTER_ONLY;
    int32_t max_latency = ACAMERA_SYNC_MAX_LATENCY_PER_FRAME_CONTROL;

    p_add_meta(m, ACAMERA_LENS_FACING, &facing, 1);
    p_add_meta(m, ACAMERA_SENSOR_ORIENTATION, &orient, 1);
    p_add_meta(m, ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL, &hw_level, 1);
    p_add_meta(m, ACAMERA_FLASH_INFO_AVAILABLE, &flash_avail, 1);
    p_add_meta(m, ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE, &ts_src, 1);
    p_add_meta(m, ACAMERA_SCALER_CROPPING_TYPE, &crop_type, 1);
    p_add_meta(m, ACAMERA_SYNC_MAX_LATENCY, &max_latency, 1);

    int32_t active_arr[4] = { 0, 0, 1280, 720 };
    int32_t pixel_arr[2]  = { 1280, 720 };
    float   phys_sz[2]    = { 4.8f, 3.6f };
    float   focal_lens[1] = { 4.0f };
    float   apertures[1]  = { 2.0f };
    float   min_focus     = 0.0f;
    float   max_zoom      = 4.0f;
    p_add_meta(m, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_arr, 4);
    p_add_meta(m, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixel_arr, 2);
    p_add_meta(m, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, phys_sz, 2);
    p_add_meta(m, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, focal_lens, 1);
    p_add_meta(m, ACAMERA_LENS_INFO_AVAILABLE_APERTURES, apertures, 1);
    p_add_meta(m, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus, 1);
    p_add_meta(m, ACAMERA_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &max_zoom, 1);

    /* Supported output stream configs: 640x480 & 1280x720 for IMPL_DEFINED, YUV_420_888, BLOB(JPEG) */
    int32_t stream_cfgs[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640,  480, 0,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, 0,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          640,  480, 0,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          1280, 720, 0,
        HAL_PIXEL_FORMAT_BLOB,                   640,  480, 0,
        HAL_PIXEL_FORMAT_BLOB,                   1280, 720, 0,
    };
    int64_t min_durs[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640,  480, 33333333LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          640,  480, 33333333LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          1280, 720, 33333333LL,
        HAL_PIXEL_FORMAT_BLOB,                   640,  480, 33333333LL,
        HAL_PIXEL_FORMAT_BLOB,                   1280, 720, 33333333LL,
    };
    int64_t stall_durs[] = {
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 640,  480, 0LL,
        HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, 1280, 720, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          640,  480, 0LL,
        HAL_PIXEL_FORMAT_YCbCr_420_888,          1280, 720, 0LL,
        HAL_PIXEL_FORMAT_BLOB,                   640,  480, 50000000LL,
        HAL_PIXEL_FORMAT_BLOB,                   1280, 720, 50000000LL,
    };
    p_add_meta(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, stream_cfgs, sizeof(stream_cfgs) / sizeof(int32_t));
    p_add_meta(m, ACAMERA_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_durs, sizeof(min_durs) / sizeof(int64_t));
    p_add_meta(m, ACAMERA_SCALER_AVAILABLE_STALL_DURATIONS, stall_durs, sizeof(stall_durs) / sizeof(int64_t));

    uint8_t caps[] = { ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE };
    int32_t max_out[3] = { 0, 2, 1 }; /* raw=0, proc=2, stall=1 */
    uint8_t pipe_depth = 4;
    int32_t partial_cnt = 1;
    p_add_meta(m, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, caps, 1);
    p_add_meta(m, ACAMERA_REQUEST_MAX_NUM_OUTPUT_STREAMS, max_out, 3);
    p_add_meta(m, ACAMERA_REQUEST_PIPELINE_MAX_DEPTH, &pipe_depth, 1);
    p_add_meta(m, ACAMERA_REQUEST_PARTIAL_RESULT_COUNT, &partial_cnt, 1);

    uint8_t ctrl_modes[] = { ACAMERA_CONTROL_MODE_OFF, ACAMERA_CONTROL_MODE_AUTO };
    uint8_t ae_modes[]   = { ACAMERA_CONTROL_AE_MODE_ON };
    uint8_t af_modes[]   = { ACAMERA_CONTROL_AF_MODE_OFF, ACAMERA_CONTROL_AF_MODE_AUTO, ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE };
    uint8_t awb_modes[]  = { ACAMERA_CONTROL_AWB_MODE_AUTO };
    uint8_t ab_modes[]   = { ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO };
    uint8_t effects[]    = { ACAMERA_CONTROL_EFFECT_MODE_OFF };
    uint8_t scenes[]     = { ACAMERA_CONTROL_SCENE_MODE_DISABLED };
    uint8_t vstab[]      = { ACAMERA_CONTROL_VIDEO_STABILIZATION_MODE_OFF };
    int32_t fps_ranges[] = { 15, 30, 30, 30 };
    int32_t ae_comp[2]   = { 0, 0 };
    int32_t ae_step[2]   = { 1, 1 };
    int32_t max_reg[3]   = { 0, 0, 0 };
    uint8_t ae_lock = 0, awb_lock = 0;

    p_add_meta(m, ACAMERA_CONTROL_AVAILABLE_MODES, ctrl_modes, sizeof(ctrl_modes));
    p_add_meta(m, ACAMERA_CONTROL_AE_AVAILABLE_MODES, ae_modes, sizeof(ae_modes));
    p_add_meta(m, ACAMERA_CONTROL_AF_AVAILABLE_MODES, af_modes, sizeof(af_modes));
    p_add_meta(m, ACAMERA_CONTROL_AWB_AVAILABLE_MODES, awb_modes, sizeof(awb_modes));
    p_add_meta(m, ACAMERA_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, ab_modes, sizeof(ab_modes));
    p_add_meta(m, ACAMERA_CONTROL_AVAILABLE_EFFECTS, effects, sizeof(effects));
    p_add_meta(m, ACAMERA_CONTROL_AVAILABLE_SCENE_MODES, scenes, sizeof(scenes));
    p_add_meta(m, ACAMERA_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, vstab, sizeof(vstab));
    p_add_meta(m, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges, 4);
    p_add_meta(m, ACAMERA_CONTROL_AE_COMPENSATION_RANGE, ae_comp, 2);
    p_add_meta(m, ACAMERA_CONTROL_AE_COMPENSATION_STEP, ae_step, 1);
    p_add_meta(m, ACAMERA_CONTROL_MAX_REGIONS, max_reg, 3);
    p_add_meta(m, ACAMERA_CONTROL_AE_LOCK_AVAILABLE, &ae_lock, 1);
    p_add_meta(m, ACAMERA_CONTROL_AWB_LOCK_AVAILABLE, &awb_lock, 1);

    int32_t thumb_sizes[] = { 0, 0, 160, 120 };
    int32_t jpeg_max = ONEOS_CAM_JPEG_MAX;
    uint8_t face_modes[] = { ACAMERA_STATISTICS_FACE_DETECT_MODE_OFF };
    int32_t max_faces = 0;
    p_add_meta(m, ACAMERA_JPEG_AVAILABLE_THUMBNAIL_SIZES, thumb_sizes, 4);
    /* ANDROID_JPEG_MAX_SIZE = ANDROID_JPEG_START + 8 (internal HAL tag not exposed in NdkCameraMetadataTags.h) */
    p_add_meta(m, ACAMERA_JPEG_START + 8, &jpeg_max, 1);
    p_add_meta(m, ACAMERA_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, face_modes, 1);
    p_add_meta(m, ACAMERA_STATISTICS_INFO_MAX_FACE_COUNT, &max_faces, 1);

    p_sort_meta(m);
    size_t sz = p_size_meta(m);
    uint8_t *copy = reinterpret_cast<uint8_t *>(malloc(sz));
    if (copy) memcpy(copy, m, sz);
    p_free_meta(m);
    *out_bytes = copy;
    *out_len = copy ? sz : 0;
    return copy != nullptr;
}

static bool build_default_request_meta(uint8_t **out_bytes, size_t *out_len) {
    if (!p_alloc_meta || !p_add_meta || !p_sort_meta || !p_size_meta) return false;
    camera_metadata *m = p_alloc_meta(32, 512);
    if (!m) return false;

    uint8_t ctrl = ACAMERA_CONTROL_MODE_AUTO;
    uint8_t ae   = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t af   = ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    uint8_t awb  = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t intent = ACAMERA_CONTROL_CAPTURE_INTENT_PREVIEW;
    int32_t fps[2] = { 15, 30 };
    uint8_t jpeg_q = 90;
    p_add_meta(m, ACAMERA_CONTROL_MODE, &ctrl, 1);
    p_add_meta(m, ACAMERA_CONTROL_AE_MODE, &ae, 1);
    p_add_meta(m, ACAMERA_CONTROL_AF_MODE, &af, 1);
    p_add_meta(m, ACAMERA_CONTROL_AWB_MODE, &awb, 1);
    p_add_meta(m, ACAMERA_CONTROL_CAPTURE_INTENT, &intent, 1);
    p_add_meta(m, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, fps, 2);
    p_add_meta(m, ACAMERA_JPEG_QUALITY, &jpeg_q, 1);

    p_sort_meta(m);
    size_t sz = p_size_meta(m);
    uint8_t *copy = reinterpret_cast<uint8_t *>(malloc(sz));
    if (copy) memcpy(copy, m, sz);
    p_free_meta(m);
    *out_bytes = copy;
    *out_len = copy ? sz : 0;
    return copy != nullptr;
}

struct StreamInfo {
    bool active;
    int32_t id;
    uint32_t width;
    uint32_t height;
    int32_t format;
};

struct CachedBuf {
    bool used;
    int32_t stream_id;
    int64_t buffer_id;
    AHardwareBuffer *hb;
};

#define MAX_PENDING_REQS 16

struct PendingReq {
    int32_t frame_num;
    int nb;
    bool wants_jpeg;
    int32_t sids[MAX_STREAMS];
    int64_t bids[MAX_STREAMS];
    AHardwareBuffer *hbs[MAX_STREAMS];
    int32_t fmts[MAX_STREAMS];
};

struct CamSession {
    pthread_mutex_t mu;
    pthread_mutex_t q_mu;
    pthread_cond_t  q_cv;
    pthread_t       worker;
    bool            worker_started;
    bool            stopping;
    PendingReq      q[MAX_PENDING_REQS];
    int             q_head;
    int             q_tail;
    int             q_count;
    uint32_t        frames_done;
    int32_t cam_id;
    AIBinder *cb;
    int bridge_sock;
    int shm_fd;
    uint8_t *shm_ptr;
    uint32_t bridge_w;
    uint32_t bridge_h;
    StreamInfo streams[MAX_STREAMS];
    CachedBuf  bufs[MAX_CACHED_BUFS];
};

static bool bridge_rpc(CamSession *s, const OneosCamReq *req, OneosCamResp *resp, int *out_fd) {
    if (out_fd) *out_fd = -1;
    if (s->bridge_sock < 0) {
        int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, g_cam_sock_path, sizeof(addr.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            close(fd);
            return false;
        }
        s->bridge_sock = fd;
    }
    if (send(s->bridge_sock, req, sizeof(*req), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(*req))) {
        close(s->bridge_sock);
        s->bridge_sock = -1;
        return false;
    }
    struct iovec iov = { resp, sizeof(*resp) };
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(s->bridge_sock, &mh, MSG_CMSG_CLOEXEC);
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != nullptr; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int rfd = -1;
            memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
            if (out_fd && *out_fd < 0) *out_fd = rfd;
            else if (rfd >= 0) close(rfd);
        }
    }
    return n == static_cast<ssize_t>(sizeof(*resp)) && resp->magic == ONEOS_CAM_MAGIC;
}

static void session_close_bridge(CamSession *s) {
    if (s->bridge_sock >= 0) {
        OneosCamReq req = { ONEOS_CAM_MAGIC, ONEOS_CAM_CMD_CLOSE, s->cam_id, 0, 0 };
        OneosCamResp resp;
        (void)bridge_rpc(s, &req, &resp, nullptr);
        close(s->bridge_sock);
        s->bridge_sock = -1;
    }
    if (s->shm_ptr && s->shm_ptr != MAP_FAILED) {
        munmap(s->shm_ptr, ONEOS_CAM_SHM_SIZE);
        s->shm_ptr = nullptr;
    }
    if (s->shm_fd >= 0) {
        close(s->shm_fd);
        s->shm_fd = -1;
    }
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (s->bufs[i].used && s->bufs[i].hb) {
            AHardwareBuffer_release(s->bufs[i].hb);
        }
        s->bufs[i].used = false;
        s->bufs[i].hb = nullptr;
    }
}

static StreamInfo *find_stream(CamSession *s, int32_t id) {
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (s->streams[i].active && s->streams[i].id == id) return &s->streams[i];
    }
    return nullptr;
}

static AHardwareBuffer *cache_or_find_buf(CamSession *s, int32_t stream_id, int64_t buffer_id,
                                          const int *fds, int nfds, const int32_t *ints, int nints,
                                          const StreamInfo *st)
{
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (s->bufs[i].used && s->bufs[i].stream_id == stream_id && s->bufs[i].buffer_id == buffer_id) {
            return s->bufs[i].hb;
        }
    }
    if (!p_ahwb_from_handle || nfds <= 0 || !st) return nullptr;

    size_t nh_bytes = sizeof(native_handle_t) + static_cast<size_t>(nfds + nints) * sizeof(int);
    native_handle_t *nh = reinterpret_cast<native_handle_t *>(calloc(1, nh_bytes));
    if (!nh) return nullptr;
    nh->version = static_cast<int>(sizeof(native_handle_t));
    nh->numFds  = nfds;
    nh->numInts = nints;
    for (int i = 0; i < nfds; i++) nh->data[i] = fds[i];
    for (int i = 0; i < nints; i++) nh->data[nfds + i] = ints[i];

    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    if (st->format == HAL_PIXEL_FORMAT_BLOB) {
        desc.width  = ONEOS_CAM_JPEG_MAX;
        desc.height = 1;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.stride = ONEOS_CAM_JPEG_MAX;
    } else {
        desc.width  = st->width;
        desc.height = st->height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
        desc.stride = (st->width + 63U) & ~63U;
    }
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    AHardwareBuffer *hb = nullptr;
    int rc = p_ahwb_from_handle(&desc, nh, 3 /* CLONE */, &hb);
    if ((rc != 0 || !hb) && st->format != HAL_PIXEL_FORMAT_BLOB) {
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        rc = p_ahwb_from_handle(&desc, nh, 3 /* CLONE */, &hb);
    }
    free(nh);
    if (rc != 0 || !hb) return nullptr;

    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (!s->bufs[i].used) {
            s->bufs[i].used = true;
            s->bufs[i].stream_id = stream_id;
            s->bufs[i].buffer_id = buffer_id;
            s->bufs[i].hb = hb;
            return hb;
        }
    }
    return hb;
}

static void fill_yuv_from_shm(AHardwareBuffer *hb, const uint8_t *shm, uint32_t sw, uint32_t sh) {
    if (!hb || !shm || sw == 0 || sh == 0) return;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);

    const uint8_t *src_y = shm;
    const uint8_t *src_u = src_y + sw * sh;
    const uint8_t *src_v = src_u + (sw / 2U) * (sh / 2U);

    AHardwareBuffer_Planes planes;
    if (AHardwareBuffer_lockPlanes(hb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &planes) == 0 &&
        planes.planeCount >= 3)
    {
        uint32_t dw = desc.width, dh = desc.height;
        uint8_t *dy = reinterpret_cast<uint8_t *>(planes.planes[0].data);
        uint8_t *du = reinterpret_cast<uint8_t *>(planes.planes[1].data);
        uint8_t *dv = reinterpret_cast<uint8_t *>(planes.planes[2].data);
        uint32_t yrs = planes.planes[0].rowStride;
        uint32_t urs = planes.planes[1].rowStride, ups = planes.planes[1].pixelStride;
        uint32_t vrs = planes.planes[2].rowStride, vps = planes.planes[2].pixelStride;

        for (uint32_t y = 0; y < dh; y++) {
            uint32_t sy = (y * sh) / dh;
            uint8_t *row = dy + y * yrs;
            const uint8_t *srow = src_y + sy * sw;
            if (dw == sw) {
                memcpy(row, srow, dw);
            } else {
                for (uint32_t x = 0; x < dw; x++) row[x] = srow[(x * sw) / dw];
            }
        }
        uint32_t cw = dw / 2U, ch = dh / 2U;
        uint32_t scw = sw / 2U, sch = sh / 2U;
        for (uint32_t y = 0; y < ch; y++) {
            uint32_t sy = (y * sch) / ch;
            uint8_t *ru = du + y * urs;
            uint8_t *rv = dv + y * vrs;
            const uint8_t *su = src_u + sy * scw;
            const uint8_t *sv = src_v + sy * scw;
            for (uint32_t x = 0; x < cw; x++) {
                uint32_t sx = (x * scw) / cw;
                ru[x * ups] = su[sx];
                rv[x * vps] = sv[sx];
            }
        }
        AHardwareBuffer_unlock(hb, nullptr);
    }
}

static void fill_jpeg_from_shm(AHardwareBuffer *hb, const uint8_t *shm, uint32_t jpeg_size) {
    if (!hb || !shm || jpeg_size == 0) return;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    void *ptr = nullptr;
    if (AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &ptr) == 0 && ptr) {
        uint32_t cap = desc.width;
        if (cap > 16 && jpeg_size + 8 <= cap) {
            uint8_t *dst = reinterpret_cast<uint8_t *>(ptr);
            memcpy(dst, shm + ONEOS_CAM_JPEG_OFFSET, jpeg_size);
            /* Camera HAL3 JPEG Blob trailer at end of buffer */
            struct { uint16_t blob_id; uint32_t blob_size; } __attribute__((packed)) trailer;
            trailer.blob_id = 0x00FF;
            trailer.blob_size = jpeg_size;
            memcpy(dst + cap - 8, &trailer, 6);
        }
        AHardwareBuffer_unlock(hb, nullptr);
    }
}

static void skip_native_handle(const AParcel *in, int *fds_out, int *nfds_out, int32_t *ints_out, int *nints_out) {
    if (nfds_out) *nfds_out = 0;
    if (nints_out) *nints_out = 0;
    int32_t present = 0;
    if (AParcel_readInt32(in, &present) != STATUS_OK || present == 0) return;
    int32_t start = AParcel_getDataPosition(in);
    int32_t size = 0;
    if (AParcel_readInt32(in, &size) != STATUS_OK || size < 4) return;
    int32_t nf = 0;
    if (AParcel_readInt32(in, &nf) == STATUS_OK && nf >= 0 && nf < 32) {
        int kept = 0;
        for (int32_t i = 0; i < nf; i++) {
            int fd = -1;
            if (AParcel_readParcelFileDescriptor(in, &fd) == STATUS_OK) {
                if (fds_out && kept < 8) fds_out[kept++] = fd;
                else if (fd >= 0) close(fd);
            }
        }
        if (nfds_out) *nfds_out = kept;
    }
    int32_t ni = 0;
    if (AParcel_readInt32(in, &ni) == STATUS_OK && ni >= 0 && ni < 128) {
        int kept = 0;
        for (int32_t i = 0; i < ni; i++) {
            int32_t v = 0;
            if (AParcel_readInt32(in, &v) == STATUS_OK && ints_out && kept < 64) {
                ints_out[kept++] = v;
            }
        }
        if (nints_out) *nints_out = kept;
    }
    AParcel_setDataPosition(in, start + size);
}

static void write_hal_stream(AParcel *out, const StreamInfo *st) {
    AParcel_writeInt32(out, 1); /* non-null HalStream */
    int32_t s = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, st->id);
    int32_t ov_fmt = (st->format == HAL_PIXEL_FORMAT_BLOB) ? HAL_PIXEL_FORMAT_BLOB : HAL_PIXEL_FORMAT_YCbCr_420_888;
    AParcel_writeInt32(out, ov_fmt);
    AParcel_writeInt64(out, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE);
    AParcel_writeInt64(out, 0); /* consumerUsage */
    AParcel_writeInt32(out, 4); /* maxBuffers */
    AParcel_writeInt32(out, 0); /* overrideDataSpace */
    AParcel_writeString(out, "", 0); /* physicalCameraId */
    AParcel_writeBool(out, false); /* supportOffline */
    AParcel_writeBool(out, false); /* V3 extra bool */
    int32_t e = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, s);
    AParcel_writeInt32(out, e - s);
    AParcel_setDataPosition(out, e);
}

static void build_result_meta_with_ts(int64_t ts_ns, uint8_t **out_bytes, size_t *out_len) {
    *out_bytes = nullptr;
    *out_len = 0;
    if (!p_alloc_meta || !p_add_meta || !p_sort_meta || !p_size_meta) return;
    camera_metadata *m = p_alloc_meta(24, 256);
    if (!m) return;
    uint8_t ctrl = ACAMERA_CONTROL_MODE_AUTO;
    uint8_t ae   = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t af   = ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    uint8_t awb  = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t ae_st = ACAMERA_CONTROL_AE_STATE_CONVERGED;
    uint8_t af_st = ACAMERA_CONTROL_AF_STATE_PASSIVE_FOCUSED;
    uint8_t awb_st = ACAMERA_CONTROL_AWB_STATE_CONVERGED;
    int64_t exp_ns = 16000000LL;
    int64_t dur_ns = 33333333LL;
    p_add_meta(m, ACAMERA_CONTROL_MODE, &ctrl, 1);
    p_add_meta(m, ACAMERA_CONTROL_AE_MODE, &ae, 1);
    p_add_meta(m, ACAMERA_CONTROL_AF_MODE, &af, 1);
    p_add_meta(m, ACAMERA_CONTROL_AWB_MODE, &awb, 1);
    p_add_meta(m, ACAMERA_CONTROL_AE_STATE, &ae_st, 1);
    p_add_meta(m, ACAMERA_CONTROL_AF_STATE, &af_st, 1);
    p_add_meta(m, ACAMERA_CONTROL_AWB_STATE, &awb_st, 1);
    p_add_meta(m, ACAMERA_SENSOR_TIMESTAMP, &ts_ns, 1);
    p_add_meta(m, ACAMERA_SENSOR_EXPOSURE_TIME, &exp_ns, 1);
    p_add_meta(m, ACAMERA_SENSOR_FRAME_DURATION, &dur_ns, 1);
    p_sort_meta(m);
    size_t sz = p_size_meta(m);
    uint8_t *copy = reinterpret_cast<uint8_t *>(malloc(sz));
    if (copy) memcpy(copy, m, sz);
    p_free_meta(m);
    *out_bytes = copy;
    *out_len = copy ? sz : 0;
}

static void send_shutter_and_result(CamSession *s, int32_t frame_num, int64_t ts_ns,
                                    const int32_t *sids, const int64_t *bids, int nbufs,
                                    bool log_frame)
{
    if (!s->cb) return;
    /* 1. notify(NotifyMsg[1] = ShutterMsg) -> tx 1 */
    binder_status_t nst = STATUS_UNKNOWN_ERROR;
    AParcel *in = nullptr, *out = nullptr;
    if (AIBinder_prepareTransaction(s->cb, &in) == STATUS_OK && in) {
        AParcel_writeInt32(in, 1); /* array len = 1 */
        AParcel_writeInt32(in, 1); /* non-null NotifyMsg */
        AParcel_writeInt32(in, 1); /* union tag = shutter (1) */
        AParcel_writeInt32(in, 1); /* non-null ShutterMsg */
        int32_t ms = AParcel_getDataPosition(in);
        AParcel_writeInt32(in, 0);
        AParcel_writeInt32(in, frame_num);
        AParcel_writeInt64(in, ts_ns);
        AParcel_writeInt64(in, ts_ns);
        int32_t me = AParcel_getDataPosition(in);
        AParcel_setDataPosition(in, ms);
        AParcel_writeInt32(in, me - ms);
        AParcel_setDataPosition(in, me);
        nst = AIBinder_transact(s->cb, FIRST_CALL_TRANSACTION + 0, &in, &out, 0);
        if (out) AParcel_delete(out);
    }

    uint8_t *rmeta = nullptr;
    size_t rmeta_sz = 0;
    build_result_meta_with_ts(ts_ns, &rmeta, &rmeta_sz);

    /* 2. processCaptureResult(CaptureResult[1]) -> tx 2 */
    binder_status_t rst = STATUS_UNKNOWN_ERROR;
    in = nullptr; out = nullptr;
    if (AIBinder_prepareTransaction(s->cb, &in) == STATUS_OK && in) {
        AParcel_writeInt32(in, 1); /* array len = 1 */
        AParcel_writeInt32(in, 1); /* non-null CaptureResult */
        int32_t rs = AParcel_getDataPosition(in);
        AParcel_writeInt32(in, 0);
        AParcel_writeInt32(in, frame_num);
        AParcel_writeInt64(in, 0); /* fmqResultSize = 0 (inline) */
        write_camera_metadata_parcel(in, rmeta ? rmeta : g_req_blob, rmeta ? rmeta_sz : g_req_size);
        /* outputBuffers[] */
        AParcel_writeInt32(in, nbufs);
        for (int i = 0; i < nbufs; i++) {
            AParcel_writeInt32(in, 1); /* non-null StreamBuffer */
            int32_t bs = AParcel_getDataPosition(in);
            AParcel_writeInt32(in, 0);
            AParcel_writeInt32(in, sids[i]);
            AParcel_writeInt64(in, bids[i]);
            write_empty_native_handle(in); /* buffer handle omitted on return */
            AParcel_writeInt32(in, 0);     /* status = OK */
            write_empty_native_handle(in); /* acquireFence */
            write_empty_native_handle(in); /* releaseFence */
            int32_t be = AParcel_getDataPosition(in);
            AParcel_setDataPosition(in, bs);
            AParcel_writeInt32(in, be - bs);
            AParcel_setDataPosition(in, be);
        }
        /* inputBuffer (streamId = -1) */
        AParcel_writeInt32(in, 1);
        {
            int32_t bs = AParcel_getDataPosition(in);
            AParcel_writeInt32(in, 0);
            AParcel_writeInt32(in, -1);
            AParcel_writeInt64(in, 0);
            write_empty_native_handle(in);
            AParcel_writeInt32(in, 0);
            write_empty_native_handle(in);
            write_empty_native_handle(in);
            int32_t be = AParcel_getDataPosition(in);
            AParcel_setDataPosition(in, bs);
            AParcel_writeInt32(in, be - bs);
            AParcel_setDataPosition(in, be);
        }
        AParcel_writeInt32(in, 1); /* partialResult = 1 */
        AParcel_writeInt32(in, 0); /* physicalCameraMetadata[] len = 0 */
        int32_t re = AParcel_getDataPosition(in);
        AParcel_setDataPosition(in, rs);
        AParcel_writeInt32(in, re - rs);
        AParcel_setDataPosition(in, re);
        rst = AIBinder_transact(s->cb, FIRST_CALL_TRANSACTION + 1, &in, &out, 0);
        if (out) AParcel_delete(out);
    }
    if (rmeta) free(rmeta);
    if (log_frame) {
        fprintf(stderr, "[oneos-cam-hal] delivered frame=%d nbufs=%d notify_st=%d res_st=%d\n",
                frame_num, nbufs, (int)nst, (int)rst);
        fflush(stderr);
    }
}

static void *session_worker_main(void *arg) {
    CamSession *s = reinterpret_cast<CamSession *>(arg);
    while (true) {
        PendingReq pr;
        pthread_mutex_lock(&s->q_mu);
        while (s->q_count == 0 && !s->stopping) {
            pthread_cond_wait(&s->q_cv, &s->q_mu);
        }
        if (s->q_count == 0 && s->stopping) {
            pthread_mutex_unlock(&s->q_mu);
            break;
        }
        pr = s->q[s->q_head];
        s->q_head = (s->q_head + 1) % MAX_PENDING_REQS;
        s->q_count--;
        pthread_mutex_unlock(&s->q_mu);

        int64_t ts = monotonic_ns();
        bool bridge_ok = false;
        OneosCamResp resp;
        memset(&resp, 0, sizeof(resp));

        pthread_mutex_lock(&s->mu);
        if (s->shm_ptr && s->shm_ptr != MAP_FAILED && !s->stopping) {
            OneosCamReq greq = { ONEOS_CAM_MAGIC,
                                 pr.wants_jpeg ? ONEOS_CAM_CMD_PHOTO : ONEOS_CAM_CMD_GRAB,
                                 s->cam_id, s->bridge_w, s->bridge_h };
            if (bridge_rpc(s, &greq, &resp, nullptr) && resp.status == 0) {
                bridge_ok = true;
                if (resp.timestamp_ns > 0) ts = resp.timestamp_ns;
                for (int b = 0; b < pr.nb; b++) {
                    if (pr.fmts[b] == HAL_PIXEL_FORMAT_BLOB) {
                        fill_jpeg_from_shm(pr.hbs[b], s->shm_ptr, resp.jpeg_size);
                    } else {
                        fill_yuv_from_shm(pr.hbs[b], s->shm_ptr, resp.width, resp.height);
                    }
                }
            }
        }
        pthread_mutex_unlock(&s->mu);

        for (int b = 0; b < pr.nb; b++) {
            if (pr.hbs[b]) AHardwareBuffer_release(pr.hbs[b]);
        }

        s->frames_done++;
        bool log_it = (s->frames_done <= 5) || ((s->frames_done % 120) == 0);
        if (log_it) {
            fprintf(stderr, "[oneos-cam-hal] worker frame=%d nb=%d hb0=%p bridge_ok=%d seq=%llu %ux%u\n",
                    pr.frame_num, pr.nb, pr.nb > 0 ? (void *)pr.hbs[0] : nullptr,
                    bridge_ok ? 1 : 0, (unsigned long long)resp.seq, resp.width, resp.height);
            fflush(stderr);
        }
        send_shutter_and_result(s, pr.frame_num, ts, pr.sids, pr.bids, pr.nb, log_it);
    }
    return nullptr;
}

static void session_stop_worker(CamSession *s) {
    if (!s->worker_started) return;
    pthread_mutex_lock(&s->q_mu);
    s->stopping = true;
    pthread_cond_broadcast(&s->q_cv);
    pthread_mutex_unlock(&s->q_mu);
    pthread_join(s->worker, nullptr);
    s->worker_started = false;
    while (s->q_count > 0) {
        PendingReq &pr = s->q[s->q_head];
        for (int b = 0; b < pr.nb; b++) {
            if (pr.hbs[b]) AHardwareBuffer_release(pr.hbs[b]);
        }
        s->q_head = (s->q_head + 1) % MAX_PENDING_REQS;
        s->q_count--;
    }
}

static void *dummy_onCreate(void *a) { return a; }
static void dummy_onDestroy(void *u) { (void)u; }
static binder_status_t dummy_onTransact(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return STATUS_UNKNOWN_TRANSACTION;
}

static void session_onDestroy(void *u) {
    CamSession *s = reinterpret_cast<CamSession *>(u);
    if (!s) return;
    session_stop_worker(s);
    pthread_mutex_lock(&s->mu);
    session_close_bridge(s);
    if (s->cb) { AIBinder_decStrong(s->cb); s->cb = nullptr; }
    pthread_mutex_unlock(&s->mu);
    pthread_cond_destroy(&s->q_cv);
    pthread_mutex_destroy(&s->q_mu);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

static binder_status_t session_onTransact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out) {
    CamSession *s = reinterpret_cast<CamSession *>(AIBinder_getUserData(binder));
    if (code == TX_GET_INTERFACE_VERSION) { write_no_exception(out); AParcel_writeInt32(out, 3); return STATUS_OK; }
    if (code == TX_GET_INTERFACE_HASH) { write_no_exception(out); AParcel_writeString(out, HASH_DEVICE, strlen(HASH_DEVICE)); return STATUS_OK; }

    int32_t method = static_cast<int32_t>(code - FIRST_CALL_TRANSACTION + 1);
    if (method != 8 || s->frames_done < 5) {
        fprintf(stderr, "[oneos-cam-hal] session_tx(cam=%d) method=%d\n", s->cam_id, method);
        fflush(stderr);
    }
    switch (method) {
        case 1: { /* close */
            session_stop_worker(s);
            pthread_mutex_lock(&s->mu);
            session_close_bridge(s);
            pthread_mutex_unlock(&s->mu);
            write_no_exception(out);
            return STATUS_OK;
        }
        case 2:   /* configureStreams */
        case 12: { /* configureStreamsV2 */
            pthread_mutex_lock(&s->mu);
            for (int i = 0; i < MAX_STREAMS; i++) s->streams[i].active = false;
            int n_streams = 0;
            int32_t cfg_present = 0;
            if (AParcel_readInt32(in, &cfg_present) == STATUS_OK && cfg_present != 0) {
                int32_t cs = AParcel_getDataPosition(in);
                int32_t csz = 0;
                if (AParcel_readInt32(in, &csz) == STATUS_OK && csz >= 4) {
                    int32_t cnt = 0;
                    if (AParcel_readInt32(in, &cnt) == STATUS_OK && cnt > 0 && cnt <= MAX_STREAMS) {
                        for (int32_t i = 0; i < cnt; i++) {
                            int32_t sp = 0;
                            if (AParcel_readInt32(in, &sp) != STATUS_OK || sp == 0) continue;
                            int32_t ss = AParcel_getDataPosition(in);
                            int32_t ssz = 0;
                            if (AParcel_readInt32(in, &ssz) == STATUS_OK && ssz >= 4) {
                                int32_t id = 0, stype = 0, w = 640, h = 480, fmt = HAL_PIXEL_FORMAT_YCbCr_420_888;
                                (void)AParcel_readInt32(in, &id);
                                (void)AParcel_readInt32(in, &stype);
                                (void)AParcel_readInt32(in, &w);
                                (void)AParcel_readInt32(in, &h);
                                (void)AParcel_readInt32(in, &fmt);
                                s->streams[n_streams].active = true;
                                s->streams[n_streams].id = id;
                                s->streams[n_streams].width = static_cast<uint32_t>(w > 0 ? w : 640);
                                s->streams[n_streams].height = static_cast<uint32_t>(h > 0 ? h : 480);
                                s->streams[n_streams].format = fmt;
                                n_streams++;
                                AParcel_setDataPosition(in, ss + ssz);
                            }
                        }
                    }
                    AParcel_setDataPosition(in, cs + csz);
                }
            }
            /* Open physical host camera via bridge on configureStreams */
            uint32_t bw = 640, bh = 480;
            for (int i = 0; i < n_streams; i++) {
                if (s->streams[i].width >= 1280) { bw = 1280; bh = 720; }
            }
            OneosCamReq req = { ONEOS_CAM_MAGIC, ONEOS_CAM_CMD_OPEN, s->cam_id, bw, bh };
            OneosCamResp resp;
            int shm_fd = -1;
            if (bridge_rpc(s, &req, &resp, &shm_fd) && resp.status == 0 && shm_fd >= 0) {
                if (s->shm_ptr && s->shm_ptr != MAP_FAILED) munmap(s->shm_ptr, ONEOS_CAM_SHM_SIZE);
                if (s->shm_fd >= 0) close(s->shm_fd);
                s->shm_fd = shm_fd;
                s->shm_ptr = reinterpret_cast<uint8_t *>(mmap(nullptr, ONEOS_CAM_SHM_SIZE, PROT_READ, MAP_SHARED, shm_fd, 0));
                s->bridge_w = resp.width;
                s->bridge_h = resp.height;
            } else if (shm_fd >= 0) {
                close(shm_fd);
            }
            fprintf(stderr, "[oneos-cam-hal] configureStreams(cam=%d) count=%d bridge=%s\n",
                    s->cam_id, n_streams, (s->shm_ptr && s->shm_ptr != MAP_FAILED) ? "OK" : "OFFLINE");
            fflush(stderr);

            write_no_exception(out);
            if (method == 12) { /* ConfigureStreamsRet parcelable wrapping HalStream[] */
                AParcel_writeInt32(out, 1);
                int32_t rs = AParcel_getDataPosition(out);
                AParcel_writeInt32(out, 0);
                AParcel_writeInt32(out, n_streams);
                for (int i = 0; i < n_streams; i++) write_hal_stream(out, &s->streams[i]);
                int32_t re = AParcel_getDataPosition(out);
                AParcel_setDataPosition(out, rs);
                AParcel_writeInt32(out, re - rs);
                AParcel_setDataPosition(out, re);
            } else {
                AParcel_writeInt32(out, n_streams);
                for (int i = 0; i < n_streams; i++) write_hal_stream(out, &s->streams[i]);
            }
            pthread_mutex_unlock(&s->mu);
            return STATUS_OK;
        }
        case 3: { /* constructDefaultRequestSettings */
            write_no_exception(out);
            write_camera_metadata_parcel(out, g_req_blob, g_req_size);
            return STATUS_OK;
        }
        case 4:  /* flush */
        case 9:  /* signalStreamFlush */
        case 11: /* repeatingRequestEnd */
            write_no_exception(out);
            return STATUS_OK;
        case 5: /* getCaptureRequestMetadataQueue */
        case 6: /* getCaptureResultMetadataQueue */
            write_no_exception(out);
            write_empty_mq_descriptor(out);
            return STATUS_OK;
        case 7: /* isReconfigurationRequired -> false */
            write_no_exception(out);
            AParcel_writeBool(out, false);
            return STATUS_OK;
        case 8: { /* processCaptureRequest(CaptureRequest[], BufferCache[]) -> int */
            int32_t req_cnt = 0;
            int32_t processed = 0;
            pthread_mutex_lock(&s->mu);
            if (AParcel_readInt32(in, &req_cnt) == STATUS_OK && req_cnt > 0 && req_cnt < 16) {
                for (int32_t r = 0; r < req_cnt; r++) {
                    int32_t rp = 0;
                    if (AParcel_readInt32(in, &rp) != STATUS_OK || rp == 0) continue;
                    int32_t rs = AParcel_getDataPosition(in);
                    int32_t rsz = 0;
                    if (AParcel_readInt32(in, &rsz) != STATUS_OK || rsz < 4) break;

                    int32_t frame_num = 0;
                    int64_t fmq_sz = 0;
                    (void)AParcel_readInt32(in, &frame_num);
                    (void)AParcel_readInt64(in, &fmq_sz);
                    /* Skip CameraMetadata settings */
                    int32_t mp = 0;
                    if (AParcel_readInt32(in, &mp) == STATUS_OK && mp != 0) {
                        int32_t ms = AParcel_getDataPosition(in), msz = 0;
                        if (AParcel_readInt32(in, &msz) == STATUS_OK && msz >= 4) AParcel_setDataPosition(in, ms + msz);
                    }
                    /* Skip StreamBuffer inputBuffer */
                    int32_t ip = 0;
                    if (AParcel_readInt32(in, &ip) == STATUS_OK && ip != 0) {
                        int32_t is = AParcel_getDataPosition(in), isz = 0;
                        if (AParcel_readInt32(in, &isz) == STATUS_OK && isz >= 4) AParcel_setDataPosition(in, is + isz);
                    }
                    /* AIDL V2/V3 CaptureRequest fields: int32 inputWidth, int32 inputHeight */
                    int32_t in_w = 0, in_h = 0;
                    (void)AParcel_readInt32(in, &in_w);
                    (void)AParcel_readInt32(in, &in_h);
                    /* Read outputBuffers[] */
                    int32_t ob_cnt = 0;
                    int32_t sids[MAX_STREAMS];
                    int64_t bids[MAX_STREAMS];
                    AHardwareBuffer *hbs[MAX_STREAMS];
                    int32_t fmts[MAX_STREAMS];
                    int nb = 0;
                    bool wants_jpeg = false;

                    if (AParcel_readInt32(in, &ob_cnt) == STATUS_OK && ob_cnt > 0 && ob_cnt <= MAX_STREAMS) {
                        for (int32_t b = 0; b < ob_cnt; b++) {
                            int32_t bp = 0;
                            if (AParcel_readInt32(in, &bp) != STATUS_OK || bp == 0) continue;
                            int32_t bs = AParcel_getDataPosition(in), bsz = 0;
                            if (AParcel_readInt32(in, &bsz) != STATUS_OK || bsz < 4) break;
                            int32_t sid = -1;
                            int64_t bid = 0;
                            (void)AParcel_readInt32(in, &sid);
                            (void)AParcel_readInt64(in, &bid);
                            int fds[8], nf = 0;
                            int32_t ints[64], ni = 0;
                            skip_native_handle(in, fds, &nf, ints, &ni);
                            StreamInfo *st = find_stream(s, sid);
                            AHardwareBuffer *hb = cache_or_find_buf(s, sid, bid, fds, nf, ints, ni, st);
                            for (int fi = 0; fi < nf; fi++) if (fds[fi] >= 0) close(fds[fi]);
                            sids[nb] = sid;
                            bids[nb] = bid;
                            hbs[nb]  = hb;
                            fmts[nb] = st ? st->format : HAL_PIXEL_FORMAT_YCbCr_420_888;
                            if (fmts[nb] == HAL_PIXEL_FORMAT_BLOB) wants_jpeg = true;
                            nb++;
                            AParcel_setDataPosition(in, bs + bsz);
                        }
                    }
                    AParcel_setDataPosition(in, rs + rsz);

                    PendingReq pr;
                    memset(&pr, 0, sizeof(pr));
                    pr.frame_num = frame_num;
                    pr.nb = nb;
                    pr.wants_jpeg = wants_jpeg;
                    for (int b = 0; b < nb; b++) {
                        pr.sids[b] = sids[b];
                        pr.bids[b] = bids[b];
                        pr.hbs[b]  = hbs[b];
                        pr.fmts[b] = fmts[b];
                        if (pr.hbs[b]) AHardwareBuffer_acquire(pr.hbs[b]);
                    }
                    pthread_mutex_lock(&s->q_mu);
                    if (s->q_count < MAX_PENDING_REQS && !s->stopping) {
                        s->q[s->q_tail] = pr;
                        s->q_tail = (s->q_tail + 1) % MAX_PENDING_REQS;
                        s->q_count++;
                        pthread_cond_signal(&s->q_cv);
                    } else {
                        for (int b = 0; b < pr.nb; b++) {
                            if (pr.hbs[b]) AHardwareBuffer_release(pr.hbs[b]);
                        }
                    }
                    pthread_mutex_unlock(&s->q_mu);
                    processed++;
                }
            }
            pthread_mutex_unlock(&s->mu);
            write_no_exception(out);
            AParcel_writeInt32(out, processed);
            return STATUS_OK;
        }
        default:
            write_no_exception(out);
            return STATUS_OK;
    }
}

static binder_status_t device_onTransact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out) {
    int cam_id = static_cast<int>(reinterpret_cast<intptr_t>(AIBinder_getUserData(binder)));
    if (cam_id < 0 || cam_id > 1) cam_id = 0;
    if (code == TX_GET_INTERFACE_VERSION) { write_no_exception(out); AParcel_writeInt32(out, 3); return STATUS_OK; }
    if (code == TX_GET_INTERFACE_HASH) { write_no_exception(out); AParcel_writeString(out, HASH_DEVICE, strlen(HASH_DEVICE)); return STATUS_OK; }

    int32_t method = static_cast<int32_t>(code - FIRST_CALL_TRANSACTION + 1);
    switch (method) {
        case 1: /* getCameraCharacteristics */
        case 2: /* getPhysicalCameraCharacteristics */
        case 12: /* getSessionCharacteristics */
            write_no_exception(out);
            write_camera_metadata_parcel(out, g_chars_blob[cam_id], g_chars_size[cam_id]);
            return STATUS_OK;
        case 3: { /* getResourceCost -> CameraResourceCost */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            int32_t s = AParcel_getDataPosition(out);
            AParcel_writeInt32(out, 0);
            AParcel_writeInt32(out, 100); /* resourceCost */
            AParcel_writeInt32(out, 0);   /* conflictingDevices[] = empty */
            int32_t e = AParcel_getDataPosition(out);
            AParcel_setDataPosition(out, s);
            AParcel_writeInt32(out, e - s);
            AParcel_setDataPosition(out, e);
            return STATUS_OK;
        }
        case 4:  /* isStreamCombinationSupported */
        case 11: /* isStreamCombinationWithSettingsSupported */
            write_no_exception(out);
            AParcel_writeBool(out, true);
            return STATUS_OK;
        case 5: { /* open(ICameraDeviceCallback) -> ICameraDeviceSession */
            AIBinder *cb = nullptr;
            (void)AParcel_readStrongBinder(in, &cb);
            if (cb && g_callback_cls) AIBinder_associateClass(cb, g_callback_cls);
            CamSession *sess = reinterpret_cast<CamSession *>(calloc(1, sizeof(CamSession)));
            pthread_mutex_init(&sess->mu, nullptr);
            pthread_mutex_init(&sess->q_mu, nullptr);
            pthread_cond_init(&sess->q_cv, nullptr);
            sess->cam_id = cam_id;
            sess->cb = cb;
            sess->bridge_sock = -1;
            sess->shm_fd = -1;
            if (pthread_create(&sess->worker, nullptr, session_worker_main, sess) == 0) {
                sess->worker_started = true;
            }
            AIBinder *sb = AIBinder_new(g_session_cls, sess);
            if (sb && p_mark_vintf) p_mark_vintf(sb);
            write_no_exception(out);
            AParcel_writeStrongBinder(out, sb);
            if (sb) AIBinder_decStrong(sb);
            return STATUS_OK;
        }
        case 10: /* constructDefaultRequestSettings */
            write_no_exception(out);
            write_camera_metadata_parcel(out, g_req_blob, g_req_size);
            return STATUS_OK;
        default:
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
    }
}

static binder_status_t provider_onTransact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out) {
    (void)binder;
    if (code == TX_GET_INTERFACE_VERSION) { write_no_exception(out); AParcel_writeInt32(out, 3); return STATUS_OK; }
    if (code == TX_GET_INTERFACE_HASH) { write_no_exception(out); AParcel_writeString(out, HASH_PROVIDER, strlen(HASH_PROVIDER)); return STATUS_OK; }

    int32_t method = static_cast<int32_t>(code - FIRST_CALL_TRANSACTION + 1);
    switch (method) {
        case 1: /* setCallback */
        case 5: /* notifyDeviceStateChange */
            write_no_exception(out);
            return STATUS_OK;
        case 2: /* getVendorTags -> [] */
        case 6: /* getConcurrentCameraIds -> [] */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        case 3: { /* getCameraIdList -> ["device@1.1/internal/0", "device@1.1/internal/1"] */
            const char *ids[2] = { "device@1.1/internal/0", "device@1.1/internal/1" };
            write_no_exception(out);
            AParcel_writeInt32(out, 2);
            AParcel_writeString(out, ids[0], static_cast<int32_t>(strlen(ids[0])));
            AParcel_writeString(out, ids[1], static_cast<int32_t>(strlen(ids[1])));
            return STATUS_OK;
        }
        case 4: { /* getCameraDeviceInterface(String name) -> ICameraDevice */
            struct StrCtx { char buf[128]; } ctx;
            memset(&ctx, 0, sizeof(ctx));
            auto alloc_cb = [](void *d, int32_t len, char **out_buf) -> bool {
                StrCtx *c = reinterpret_cast<StrCtx *>(d);
                if (len <= 0 || len >= static_cast<int32_t>(sizeof(c->buf))) { if (out_buf) *out_buf = nullptr; return true; }
                if (out_buf) *out_buf = c->buf;
                return true;
            };
            (void)AParcel_readString(in, &ctx, alloc_cb);
            int cam_id = (strstr(ctx.buf, "/1") != nullptr) ? 1 : 0;
            AIBinder *dev = AIBinder_new(g_device_cls, reinterpret_cast<void *>(static_cast<intptr_t>(cam_id)));
            if (dev && p_mark_vintf) p_mark_vintf(dev);
            fprintf(stderr, "[oneos-cam-hal] getCameraDeviceInterface(\"%s\") -> cam_id=%d\n", ctx.buf, cam_id);
            fflush(stderr);
            write_no_exception(out);
            AParcel_writeStrongBinder(out, dev);
            if (dev) AIBinder_decStrong(dev);
            return STATUS_OK;
        }
        case 7: /* isConcurrentStreamCombinationSupported -> false */
            write_no_exception(out);
            AParcel_writeBool(out, false);
            return STATUS_OK;
        default:
            write_no_exception(out);
            return STATUS_OK;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
    void *hn = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW);
    void *hm = dlopen("/system/lib64/libcamera_metadata.so", RTLD_NOW);
    if (!hb || !hm) {
        fprintf(stderr, "[oneos-cam-hal] FATAL dlopen failed b=%p m=%p\n", hb, hm);
        return 1;
    }
    p_add_service = reinterpret_cast<fn_add_service>(dlsym(hb, "AServiceManager_addService"));
    p_start_pool  = reinterpret_cast<fn_start_pool>(dlsym(hb, "ABinderProcess_startThreadPool"));
    p_join_pool   = reinterpret_cast<fn_join_pool>(dlsym(hb, "ABinderProcess_joinThreadPool"));
    p_mark_vintf  = reinterpret_cast<fn_mark_vintf>(dlsym(hb, "AIBinder_markVintfStability"));
    if (hn) p_ahwb_from_handle = reinterpret_cast<fn_ahwb_create_from_handle>(dlsym(hn, "AHardwareBuffer_createFromHandle"));

    p_alloc_meta = reinterpret_cast<fn_alloc_meta>(dlsym(hm, "allocate_camera_metadata"));
    p_add_meta   = reinterpret_cast<fn_add_meta>(dlsym(hm, "add_camera_metadata_entry"));
    p_sort_meta  = reinterpret_cast<fn_sort_meta>(dlsym(hm, "sort_camera_metadata"));
    p_size_meta  = reinterpret_cast<fn_size_meta>(dlsym(hm, "get_camera_metadata_size"));
    p_free_meta  = reinterpret_cast<fn_free_meta>(dlsym(hm, "free_camera_metadata"));

    if (!build_characteristics(0, &g_chars_blob[0], &g_chars_size[0]) ||
        !build_characteristics(1, &g_chars_blob[1], &g_chars_size[1]) ||
        !build_default_request_meta(&g_req_blob, &g_req_size)) {
        fprintf(stderr, "[oneos-cam-hal] FATAL failed to build camera_metadata blobs\n");
        return 2;
    }

    g_provider_cls = AIBinder_Class_define(DESC_PROVIDER, dummy_onCreate, dummy_onDestroy, provider_onTransact);
    g_device_cls   = AIBinder_Class_define(DESC_DEVICE,   dummy_onCreate, dummy_onDestroy, device_onTransact);
    g_session_cls  = AIBinder_Class_define(DESC_SESSION,  dummy_onCreate, session_onDestroy, session_onTransact);
    g_callback_cls = AIBinder_Class_define(DESC_CALLBACK, dummy_onCreate, dummy_onDestroy, dummy_onTransact);

    AIBinder *svc = AIBinder_new(g_provider_cls, nullptr);
    if (!svc) return 3;
    if (p_mark_vintf) p_mark_vintf(svc);

    p_start_pool();
    binder_status_t st = p_add_service(svc, SERVICE_NAME);
    fprintf(stderr, "[oneos-cam-hal] addService(%s) status=%d chars0=%zu chars1=%zu\n",
            SERVICE_NAME, static_cast<int>(st), g_chars_size[0], g_chars_size[1]);
    fflush(stderr);
    if (st != STATUS_OK) return 4;

    p_join_pool();
    return 0;
}
