/*
 * oneos_watchdog.c — Phase 2 Dual Safety Watchdog for oneos-xiaomi (charoite / MT6789)
 *
 * Dual fail-safe guarantees (zero-reboot, zero-brick):
 *   1. Hardware Key Combo: monitors all /dev/input/event* devices supporting
 *      KEY_VOLUMEUP (115, event0 mtk-pmic-keys) and KEY_VOLUMEDOWN (114, event1 mtk-kpd).
 *      Holding BOTH simultaneously for --hold-ms (default 3000 ms) immediately triggers
 *      guest teardown and returns control to host HyperOS 3.
 *   2. Automatic Return Timer: if --timeout seconds (default 60s) elapse without an
 *      explicit confirmation file (/data/adb/oneos-mi/run/watchdog.confirm), automatically
 *      triggers guest teardown and returns control to host HyperOS 3.
 *      (Even after confirmation, the hardware Vol+ & Vol- 3s combo ALWAYS remains active.)
 *
 * Usage:
 *   oneos-watchdog [--timeout SEC] [--hold-ms MS] [--confirm-file PATH]
 *                  [--target-pid PID] [--on-trigger SCRIPT] [--dry-run]
 *
 * Exit codes:
 *   0  : Stopped cleanly by SIGTERM/SIGINT (normal guest exit)
 *   10 : Triggered by Vol+ & Vol- hardware key combo
 *   11 : Triggered by automatic safety timeout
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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_EVDEVS 16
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

static bool has_key(int fd, int keycode) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long keybits[NBITS(KEY_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_KEY, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) return false;
    return TEST_BIT(keycode, keybits) != 0;
}

static void run_recovery(pid_t target_pid, const char *on_trigger, bool dry_run) {
    if (dry_run) {
        printf("WATCHDOG_DRY_RUN=1 (no host/guest services touched)\n");
        fflush(stdout);
        return;
    }
    if (target_pid > 1) {
        (void)kill(-target_pid, SIGTERM);
        (void)kill(target_pid, SIGTERM);
        usleep(400000);
        (void)kill(-target_pid, SIGKILL);
        (void)kill(target_pid, SIGKILL);
    }
    if (on_trigger && on_trigger[0]) {
        pid_t p = fork();
        if (p == 0) {
            execl("/system/bin/sh", "sh", on_trigger, (char *)NULL);
            _exit(127);
        } else if (p > 0) {
            int st = 0;
            (void)waitpid(p, &st, 0);
        }
    }
}

int main(int argc, char **argv) {
    int timeout_sec = 60;
    int hold_ms = 3000;
    const char *confirm_file = "/data/adb/oneos-mi/run/watchdog.confirm";
    const char *on_trigger = "/data/adb/oneos-mi/bin/guest_stop.sh";
    pid_t target_pid = 0;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--confirm-file") == 0 && i + 1 < argc) {
            confirm_file = argv[++i];
        } else if (strcmp(argv[i], "--on-trigger") == 0 && i + 1 < argc) {
            on_trigger = argv[++i];
        } else if (strcmp(argv[i], "--target-pid") == 0 && i + 1 < argc) {
            target_pid = (pid_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        }
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);

    struct pollfd fds[MAX_EVDEVS];
    int nfds = 0;
    bool found_vol_up = false, found_vol_down = false;

    for (int i = 0; i < 32 && nfds < MAX_EVDEVS; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        bool vu = has_key(fd, KEY_VOLUMEUP);
        bool vd = has_key(fd, KEY_VOLUMEDOWN);
        if (vu || vd) {
            char name[128] = "unknown";
            (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            printf("WATCHDOG_EVDEV path=%s name=\"%s\" vol_up=%d vol_down=%d\n",
                   path, name, vu ? 1 : 0, vd ? 1 : 0);
            fds[nfds].fd = fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
            if (vu) found_vol_up = true;
            if (vd) found_vol_down = true;
        } else {
            close(fd);
        }
    }
    printf("WATCHDOG_READY nfds=%d vol_up=%d vol_down=%d timeout_sec=%d hold_ms=%d dry_run=%d\n",
           nfds, found_vol_up ? 1 : 0, found_vol_down ? 1 : 0,
           timeout_sec, hold_ms, dry_run ? 1 : 0);
    fflush(stdout);

    bool vol_up_down = false;
    bool vol_down_down = false;
    uint64_t combo_start_ms = 0;
    uint64_t start_ms = now_ms();
    bool confirmed = false;
    int exit_code = 0;

    while (!g_stop) {
        int rc = poll(fds, (nfds_t)nfds, 100);
        if (rc > 0) {
            for (int i = 0; i < nfds; i++) {
                if (!(fds[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(fds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code == KEY_VOLUMEUP) {
                        vol_up_down = (ev.value != 0);
                    } else if (ev.code == KEY_VOLUMEDOWN) {
                        vol_down_down = (ev.value != 0);
                    }
                }
            }
        }

        uint64_t t = now_ms();

        /* 1. Hardware key combo watchdog (Vol+ & Vol- held >= hold_ms) */
        if (vol_up_down && vol_down_down) {
            if (combo_start_ms == 0) {
                combo_start_ms = t;
                printf("WATCHDOG_COMBO_PRESSED=1\n");
                fflush(stdout);
            } else if ((int64_t)(t - combo_start_ms) >= hold_ms) {
                printf("WATCHDOG_TRIGGER=KEY_COMBO held_ms=%llu\n",
                       (unsigned long long)(t - combo_start_ms));
                fflush(stdout);
                run_recovery(target_pid, on_trigger, dry_run);
                exit_code = 10;
                break;
            }
        } else {
            combo_start_ms = 0;
        }

        /* 2. Automatic return timer watchdog */
        if (timeout_sec > 0 && !confirmed) {
            struct stat st;
            if (confirm_file && confirm_file[0] && stat(confirm_file, &st) == 0) {
                confirmed = true;
                printf("WATCHDOG_CONFIRMED=1 (auto-return timer disarmed; Vol+ & Vol- 3s remains active)\n");
                fflush(stdout);
            } else if ((int64_t)(t - start_ms) >= (int64_t)timeout_sec * 1000LL) {
                printf("WATCHDOG_TRIGGER=TIMEOUT elapsed_ms=%llu\n",
                       (unsigned long long)(t - start_ms));
                fflush(stdout);
                run_recovery(target_pid, on_trigger, dry_run);
                exit_code = 11;
                break;
            }
        }
    }

    for (int i = 0; i < nfds; i++) {
        close(fds[i].fd);
    }
    return exit_code;
}
