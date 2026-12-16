/*
 * oneos_cam_proto.h — Shared Host <-> Guest Camera2 Bridge Protocol (ErvinOS)
 *
 * Transport: AF_UNIX SOCK_SEQPACKET at /data/oneos_ipc/camera.sock
 *            (host: /data/adb/oneos-mi/run/ipc/camera.sock)
 * - Zero MTK ISP conflict: host daemon uses standard Android Camera2 NDK (libcamera2ndk.so)
 *   only when guest actually opens a camera, and releases it immediately on close/Standby.
 * - Live YUV_420_888 preview frames & JPEG photos are transferred via a shared memfd passed
 *   once over SCM_RIGHTS on OPEN (zero socket fragmentation, ~1 ms copy).
 */

#ifndef ONEOS_CAM_PROTO_H
#define ONEOS_CAM_PROTO_H

#include <stdint.h>

#define ONEOS_CAM_MAGIC       0x314D4143U /* "CAM1" */
#define ONEOS_CAM_CMD_OPEN    1U
#define ONEOS_CAM_CMD_GRAB    2U
#define ONEOS_CAM_CMD_CLOSE   3U
#define ONEOS_CAM_CMD_PHOTO   4U

#define ONEOS_CAM_MAX_W       1280U
#define ONEOS_CAM_MAX_H       720U
#define ONEOS_CAM_YUV_MAX     (ONEOS_CAM_MAX_W * ONEOS_CAM_MAX_H * 3U / 2U)
#define ONEOS_CAM_JPEG_MAX    (2U * 1024U * 1024U)

typedef struct {
    uint32_t magic;
    uint32_t cmd;       /* ONEOS_CAM_CMD_* */
    int32_t  cam_id;    /* 0 = BACK, 1 = FRONT */
    uint32_t width;     /* requested width (e.g. 640 or 1280) */
    uint32_t height;    /* requested height (e.g. 480 or 720) */
} OneosCamReq;

typedef struct {
    uint32_t magic;
    int32_t  status;    /* 0 = OK, <0 = error */
    uint32_t width;
    uint32_t height;
    uint32_t y_size;    /* width * height */
    uint32_t uv_size;   /* (width/2) * (height/2) for U and V each (I420 planar) */
    uint32_t jpeg_size; /* >0 if JPEG photo buffer is populated */
    uint64_t seq;
    int64_t  timestamp_ns;
} OneosCamResp;

/* Layout inside shared memfd (mapped in both host bridge and guest provider):
 *   [0 .. ONEOS_CAM_YUV_MAX - 1]                  : I420 planar Y (w*h), U (w*h/4), V (w*h/4)
 *   [ONEOS_CAM_YUV_MAX .. ONEOS_CAM_SHM_SIZE - 1] : JPEG photo bytes (up to 2 MiB)
 */
#define ONEOS_CAM_JPEG_OFFSET ONEOS_CAM_YUV_MAX
#define ONEOS_CAM_SHM_SIZE    (ONEOS_CAM_YUV_MAX + ONEOS_CAM_JPEG_MAX)

#endif /* ONEOS_CAM_PROTO_H */
