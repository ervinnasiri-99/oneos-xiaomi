/*
 * oneos_touch_router.c — Phase 2 Isolated Touch Grab & Router for oneos-xiaomi
 *
 * - Auto-discovers the physical touchscreen evdev node (goodix_ts / event3 on charoite)
 *   by checking EV_ABS + ABS_MT_POSITION_X + ABS_MT_POSITION_Y.
 * - In --dry-run mode: opens read-only (NO EVIOCGRAB), prints device metadata, exits 0.
 * - In live mode: acquires EVIOCGRAB so host HyperOS 3 receives ZERO touches while
 *   guest AOSP 16 is displayed fullscreen, and emits simple gesture lines
 *   ("TAP x y", "SWIPE x1 y1 x2 y2 ms") to --out-fifo (read inside guest container).
 * - On SIGTERM/SIGINT (e.g. from oneos-watchdog Vol+&Vol- 3s or 60s timer), immediately
 *   releases EVIOCGRAB so host HyperOS 3 touch returns in < 1 ms.
 */

#define _GNU_SOURCE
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
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static bool is_touchscreen(int fd) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long absbits[NBITS(ABS_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_ABS, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) return false;
    return TEST_BIT(ABS_MT_POSITION_X, absbits) && TEST_BIT(ABS_MT_POSITION_Y, absbits);
}

int main(int argc, char **argv) {
    int screen_w = 1080;
    int screen_h = 2392;
    const char *out_path = NULL;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            screen_w = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            screen_h = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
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

    int max_x = (abs_x.maximum > abs_x.minimum) ? (abs_x.maximum - abs_x.minimum) : screen_w;
    int max_y = (abs_y.maximum > abs_y.minimum) ? (abs_y.maximum - abs_y.minimum) : screen_h;
    printf("TOUCH_EVDEV path=%s name=\"%s\" raw_x=%d..%d raw_y=%d..%d target=%dx%d dry_run=%d\n",
           tpath, tname, abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
           screen_w, screen_h, dry_run ? 1 : 0);
    fflush(stdout);

    if (dry_run) {
        close(tfd);
        return 0;
    }

    int out_fd = STDOUT_FILENO;
    if (out_path && out_path[0]) {
        int fd = open(out_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) out_fd = fd;
    }

    if (ioctl(tfd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "TOUCH_ROUTER_ERR=grab_failed errno=%d\n", errno);
        if (out_fd != STDOUT_FILENO) close(out_fd);
        close(tfd);
        return 2;
    }
    printf("TOUCH_GRABBED=1\n");
    fflush(stdout);

    bool touching = false;
    int cur_x = 0, cur_y = 0;
    int down_x = 0, down_y = 0;
    uint64_t down_ms = 0;
    bool down_recorded = false;

    struct pollfd pfd = { .fd = tfd, .events = POLLIN, .revents = 0 };
    while (!g_stop) {
        int rc = poll(&pfd, 1, 100);
        if (rc <= 0) continue;
        struct input_event ev;
        while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_MT_POSITION_X) {
                    cur_x = (int)(((int64_t)(ev.value - abs_x.minimum) * screen_w) / max_x);
                    if (cur_x < 0) cur_x = 0;
                    if (cur_x >= screen_w) cur_x = screen_w - 1;
                } else if (ev.code == ABS_MT_POSITION_Y) {
                    cur_y = (int)(((int64_t)(ev.value - abs_y.minimum) * screen_h) / max_y);
                    if (cur_y < 0) cur_y = 0;
                    if (cur_y >= screen_h) cur_y = screen_h - 1;
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    if (ev.value >= 0) {
                        touching = true;
                        down_recorded = false;
                    } else {
                        if (touching && down_recorded) {
                            uint64_t dur = now_ms() - down_ms;
                            if (dur < 50) dur = 50;
                            if (dur > 2000) dur = 2000;
                            int dx = cur_x - down_x;
                            int dy = cur_y - down_y;
                            char line[128];
                            int n = 0;
                            if (dx * dx + dy * dy <= 900) {
                                n = snprintf(line, sizeof(line), "TAP %d %d\n", cur_x, cur_y);
                            } else {
                                n = snprintf(line, sizeof(line), "SWIPE %d %d %d %d %llu\n",
                                             down_x, down_y, cur_x, cur_y, (unsigned long long)dur);
                            }
                            if (n > 0) {
                                (void)write(out_fd, line, (size_t)n);
                            }
                        }
                        touching = false;
                        down_recorded = false;
                    }
                }
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                if (touching && !down_recorded) {
                    down_x = cur_x;
                    down_y = cur_y;
                    down_ms = now_ms();
                    down_recorded = true;
                }
            }
        }
    }

    (void)ioctl(tfd, EVIOCGRAB, 0);
    close(tfd);
    if (out_fd != STDOUT_FILENO) close(out_fd);
    printf("TOUCH_RELEASED=1\n");
    fflush(stdout);
    return 0;
}
