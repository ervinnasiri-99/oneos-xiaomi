/*
 * oneos_frame_proto.h — Shared v2 Zero-Copy DMA-BUF Frame IPC Protocol
 *
 * Transport: AF_UNIX / SOCK_SEQPACKET at /data/oneos_ipc/frame.sock (host: /data/adb/oneos-mi/run/ipc/frame.sock)
 * - Guest oneos-headless-composer3 connects as client whenever host presenter is listening.
 * - Host oneos-display-presenter listens as server and can disconnect/reconnect for <1s Standby/Resume.
 */

#ifndef ONEOS_FRAME_PROTO_H
#define ONEOS_FRAME_PROTO_H

#include <stdint.h>

#define ONEOS_FRAME_MAGIC       0x3246534FU /* "OSF2" */
#define ONEOS_MSG_DEFINE_SLOT   1U
#define ONEOS_MSG_PRESENT       2U
#define ONEOS_MSG_PRESENT_ACK   3U

#define ONEOS_MAX_SLOTS         16
#define ONEOS_MAX_FDS           8
#define ONEOS_MAX_INTS          64

typedef struct {
    uint32_t magic;
    uint32_t type;      /* ONEOS_MSG_DEFINE_SLOT or ONEOS_MSG_PRESENT */
    int32_t  slot;      /* 0..ONEOS_MAX_SLOTS-1 */
    uint32_t width;     /* e.g. 1080 */
    uint32_t height;    /* e.g. 2392 */
    uint32_t stride;    /* 0 = presenter uses probed GPU stride */
    uint32_t format;    /* AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM (1) */
    uint32_t num_fds;   /* DEFINE_SLOT: native_handle numFds; PRESENT: 0 or 1 (acquireFenceFd) */
    uint32_t num_ints;  /* DEFINE_SLOT: native_handle numInts */
    int32_t  ints[ONEOS_MAX_INTS];
} OneosFrameMsg;

typedef struct {
    uint32_t magic;
    uint32_t type;      /* ONEOS_MSG_PRESENT_ACK */
    int32_t  slot;      /* slot presented */
    uint32_t has_fence; /* 1 if a hardware present/release fence FD is attached via SCM_RIGHTS */
} OneosFrameAck;

#endif /* ONEOS_FRAME_PROTO_H */
