/*
 * oneos_touch_router.c — Phase 2 v2 120 Hz Multi-Touch Router for ErvinOS (charoite / goodix_ts)
 *
 * - Auto-discovers physical touchscreen evdev (/dev/input/event3 goodix_ts on charoite).
 * - In --dry-run mode: opens read-only (NO EVIOCGRAB), prints metadata, exits 0.
 * - In live mode: holds EVIOCGRAB so host HyperOS 3 receives ZERO touches while
 *   guest OS is displayed fullscreen, parses full Linux MT Protocol B (up to 10 fingers),
 *   and streams real-time OneosTouchPacket frames over --out-sock (AF_UNIX SOCK_SEQPACKET)
 *   to guest oneos-input-injector (<0.2ms latency, pinch/zoom/120Hz scroll!).
 * - On SIGTERM/SIGINT, releases EVIOCGRAB in <1ms so host HyperOS 3 touch returns instantly.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_touch_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

#define AMOTION_ACTION_DOWN          0
#define AMOTION_ACTION_UP            1
#define AMOTION_ACTION_MOVE          2
#define AMOTION_ACTION_POINTER_DOWN  5
#define AMOTION_ACTION_POINTER_UP    6

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* Keep host HyperOS 3 screen awake while user actively touches ErvinOS (never mutates user timeout!) */
typedef AIBinder *(*fn_check_service)(const char *instance);
static AIBinder *g_power_svc = NULL;
static AIBinder_Class *g_power_cls = NULL;
static int64_t g_last_power_poke_ms = 0;

static void *pwr_onCreate(void *a) { return a; }
static void pwr_onDestroy(void *u) { (void)u; }
static binder_status_t pwr_onTransact(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return STATUS_UNKNOWN_TRANSACTION;
}

static void init_host_power_poke(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return;
    fn_check_service check_svc = (fn_check_service)dlsym(h, "AServiceManager_checkService");
    if (!check_svc) return;
    g_power_cls = AIBinder_Class_define("android.os.IPowerManager", pwr_onCreate, pwr_onDestroy, pwr_onTransact);
    g_power_svc = check_svc("power");
    if (g_power_svc && g_power_cls) {
        AIBinder_associateClass(g_power_svc, g_power_cls);
    }
}

static void poke_host_user_activity(bool force) {
    if (!g_power_svc) return;
    int64_t now_ms = now_ns() / 1000000LL;
    if (!force && (now_ms - g_last_power_poke_ms) < 5000LL) return;
    g_last_power_poke_ms = now_ms;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(g_power_svc, &in) == STATUS_OK && in) {
        /* Android 16 IPowerManager.userActivity(int displayId, long eventTime, int event, int flags) = tx 15
         * Use FLAG_ONEWAY (non-blocking) so touch routing NEVER stalls waiting on host PowerManager! */
        AParcel_writeInt32(in, 0);      /* DEFAULT_DISPLAY */
        AParcel_writeInt64(in, now_ms); /* uptimeMillis */
        AParcel_writeInt32(in, 2);      /* USER_ACTIVITY_EVENT_TOUCH */
        AParcel_writeInt32(in, 0);      /* flags */
        (void)AIBinder_transact(g_power_svc, 15, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static bool is_touchscreen(int fd) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long absbits[NBITS(ABS_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_ABS, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) return false;
    return TEST_BIT(ABS_MT_POSITION_X, absbits) && TEST_BIT(ABS_MT_POSITION_Y, absbits);
}

typedef struct {
    bool  active;
    bool  was_active;
    int32_t tracking_id;
    float x;
    float y;
} MtSlot;

static int connect_touch_sock(const char *path) {
    if (!path || !path[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_mt_packet(int *sock_fd, const char *sock_path, const OneosTouchPacket *pkt) {
    poke_host_user_activity(false);
    if (*sock_fd < 0) {
        *sock_fd = connect_touch_sock(sock_path);
    }
    if (*sock_fd >= 0) {
        ssize_t n = send(*sock_fd, pkt, sizeof(*pkt), MSG_NOSIGNAL);
        if (n != (ssize_t)sizeof(*pkt)) {
            close(*sock_fd);
            *sock_fd = -1;
        }
    }
}

static int build_pointer_list(const MtSlot *slots, bool use_prev_for_slot, int extra_slot,
                              int32_t *ids, float *xs, float *ys, int *extra_idx)
{
    int cnt = 0;
    if (extra_idx) *extra_idx = 0;
    for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
        bool inc = slots[i].active || (use_prev_for_slot && i == extra_slot);
        if (!inc) continue;
        if (extra_idx && i == extra_slot) *extra_idx = cnt;
        ids[cnt] = i;
        xs[cnt]  = slots[i].x;
        ys[cnt]  = slots[i].y;
        cnt++;
    }
    return cnt;
}

int main(int argc, char **argv) {
    int screen_w = 1080;
    int screen_h = 2392;
    const char *out_sock = NULL;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            screen_w = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            screen_h = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--out-sock") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc) {
            out_sock = argv[++i];
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        }
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    int tfd = -1;
    char tpath[64] = "";
    char tname[128] = "unknown";
    struct input_absinfo abs_x, abs_y;
    memset(&abs_x, 0, sizeof(abs_x));
    memset(&abs_y, 0, sizeof(abs_y));

    for (int i = 0; i < 32; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (is_touchscreen(fd)) {
            tfd = fd;
            strncpy(tpath, path, sizeof(tpath) - 1);
            (void)ioctl(fd, EVIOCGNAME(sizeof(tname) - 1), tname);
            (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
            (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
            break;
        }
        close(fd);
    }

    if (tfd < 0) {
        fprintf(stderr, "TOUCH_ROUTER_ERR=no_touchscreen_found\n");
        return 1;
    }

    float range_x = (abs_x.maximum > abs_x.minimum) ? (float)(abs_x.maximum - abs_x.minimum) : (float)screen_w;
    float range_y = (abs_y.maximum > abs_y.minimum) ? (float)(abs_y.maximum - abs_y.minimum) : (float)screen_h;
    printf("TOUCH_EVDEV path=%s name=\"%s\" raw_x=%d..%d raw_y=%d..%d target=%dx%d mt_proto=B dry_run=%d\n",
           tpath, tname, abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
           screen_w, screen_h, dry_run ? 1 : 0);
    fflush(stdout);

    if (dry_run) {
        close(tfd);
        return 0;
    }

    if (ioctl(tfd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "TOUCH_ROUTER_ERR=grab_failed errno=%d\n", errno);
        close(tfd);
        return 2;
    }
    printf("TOUCH_GRABBED=1\n");
    fflush(stdout);
    init_host_power_poke();
    poke_host_user_activity(true);

    int sock_fd = connect_touch_sock(out_sock);
    MtSlot slots[ONEOS_MAX_POINTERS];
    memset(slots, 0, sizeof(slots));
    int cur_slot = 0;
    int64_t down_time_ns = 0;
    uint64_t packets_sent = 0;

    struct pollfd pfd = { .fd = tfd, .events = POLLIN, .revents = 0 };
    while (!g_stop) {
        int rc = poll(&pfd, 1, 100);
        if (rc <= 0) continue;
        struct input_event ev;
        while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_MT_SLOT) {
                    if (ev.value >= 0 && ev.value < ONEOS_MAX_POINTERS) {
                        cur_slot = ev.value;
                    }
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    if (ev.value >= 0) {
                        slots[cur_slot].active = true;
                        slots[cur_slot].tracking_id = ev.value;
                    } else {
                        slots[cur_slot].active = false;
                        slots[cur_slot].tracking_id = -1;
                    }
                } else if (ev.code == ABS_MT_POSITION_X) {
                    float x = ((float)(ev.value - abs_x.minimum) * (float)screen_w) / range_x;
                    if (x < 0.0f) x = 0.0f;
                    if (x >= (float)screen_w) x = (float)(screen_w - 1);
                    slots[cur_slot].x = x;
                } else if (ev.code == ABS_MT_POSITION_Y) {
                    float y = ((float)(ev.value - abs_y.minimum) * (float)screen_h) / range_y;
                    if (y < 0.0f) y = 0.0f;
                    if (y >= (float)screen_h) y = (float)(screen_h - 1);
                    slots[cur_slot].y = y;
                }
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                int64_t t_ns = now_ns();
                int prev_active = 0;
                int now_active = 0;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (slots[i].was_active) prev_active++;
                    if (slots[i].active) now_active++;
                }

                /* 1. Handle newly lifted pointers (POINTER_UP / UP) */
                int running_cnt = prev_active;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (slots[i].was_active && !slots[i].active) {
                        OneosTouchPacket pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.magic = ONEOS_TOUCH_MAGIC;
                        pkt.down_time_ns = down_time_ns;
                        pkt.event_time_ns = t_ns;
                        /* Temporarily include all still-was_active pointers for UP/POINTER_UP */
                        int idx = 0;
                        int cnt = 0;
                        for (int j = 0; j < ONEOS_MAX_POINTERS; j++) {
                            if (!slots[j].was_active) continue;
                            if (j == i) idx = cnt;
                            pkt.ids[cnt] = j;
                            pkt.xs[cnt]  = slots[j].x;
                            pkt.ys[cnt]  = slots[j].y;
                            cnt++;
                        }
                        pkt.count = cnt;
                        pkt.action = (running_cnt == 1)
                            ? AMOTION_ACTION_UP
                            : (AMOTION_ACTION_POINTER_UP | (idx << 8));
                        send_mt_packet(&sock_fd, out_sock, &pkt);
                        packets_sent++;
                        slots[i].was_active = false;
                        running_cnt--;
                    }
                }

                /* 2. Handle newly pressed pointers (DOWN / POINTER_DOWN) */
                bool emitted_down = false;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (!slots[i].was_active && slots[i].active) {
                        slots[i].was_active = true;
                        running_cnt++;
                        if (running_cnt == 1) down_time_ns = t_ns;
                        OneosTouchPacket pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.magic = ONEOS_TOUCH_MAGIC;
                        pkt.down_time_ns = down_time_ns;
                        pkt.event_time_ns = t_ns;
                        int idx = 0;
                        int cnt = 0;
                        for (int j = 0; j < ONEOS_MAX_POINTERS; j++) {
                            if (!slots[j].was_active) continue;
                            if (j == i) idx = cnt;
                            pkt.ids[cnt] = j;
                            pkt.xs[cnt]  = slots[j].x;
                            pkt.ys[cnt]  = slots[j].y;
                            cnt++;
                        }
                        pkt.count = cnt;
                        pkt.action = (running_cnt == 1)
                            ? AMOTION_ACTION_DOWN
                            : (AMOTION_ACTION_POINTER_DOWN | (idx << 8));
                        send_mt_packet(&sock_fd, out_sock, &pkt);
                        packets_sent++;
                        emitted_down = true;
                    }
                }

                /* 3. Handle MOVE for active pointers */
                if (!emitted_down && now_active > 0) {
                    OneosTouchPacket pkt;
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.magic = ONEOS_TOUCH_MAGIC;
                    pkt.action = AMOTION_ACTION_MOVE;
                    pkt.down_time_ns = down_time_ns;
                    pkt.event_time_ns = t_ns;
                    pkt.count = build_pointer_list(slots, false, -1, pkt.ids, pkt.xs, pkt.ys, NULL);
                    if (pkt.count > 0) {
                        send_mt_packet(&sock_fd, out_sock, &pkt);
                        packets_sent++;
                    }
                }
            }
        }
    }

    (void)ioctl(tfd, EVIOCGRAB, 0);
    close(tfd);
    if (sock_fd >= 0) close(sock_fd);
    printf("TOUCH_RELEASED=1 packets=%llu\n", (unsigned long long)packets_sent);
    fflush(stdout);
    return 0;
}
