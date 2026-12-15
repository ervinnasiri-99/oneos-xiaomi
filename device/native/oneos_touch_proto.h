/*
 * oneos_touch_proto.h — Shared v2 120 Hz 10-Finger Multi-Touch IPC Protocol (ErvinOS)
 *
 * Transport: AF_UNIX / SOCK_SEQPACKET at /data/oneos_ipc/touch.sock
 * - Guest oneos-input-injector listens as server (stays alive across <1s Standby/Resume).
 * - Host oneos-touch-router connects as client whenever fullscreen is active.
 */

#ifndef ONEOS_TOUCH_PROTO_H
#define ONEOS_TOUCH_PROTO_H

#include <stdint.h>

#define ONEOS_TOUCH_MAGIC   0x3254534FU /* "OST2" */
#define ONEOS_MAX_POINTERS  10

typedef struct {
    uint32_t magic;
    int32_t  action;       /* AMOTION_EVENT_ACTION_* */
    int32_t  count;        /* 1..ONEOS_MAX_POINTERS */
    int32_t  reserved;
    int64_t  down_time_ns;
    int64_t  event_time_ns;
    int32_t  ids[ONEOS_MAX_POINTERS];
    float    xs[ONEOS_MAX_POINTERS];
    float    ys[ONEOS_MAX_POINTERS];
} OneosTouchPacket;

#endif /* ONEOS_TOUCH_PROTO_H */
