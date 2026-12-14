/*
 * oneos-prop-sink — Sandboxed /dev/socket/property_service sink for Phase 1
 * isolated AOSP 16 container.
 *
 * - Accepts Android Bionic __system_property_set() (PROP_MSG_SETPROP2) requests
 *   inside the container's isolated /dev/socket tmpfs and replies PROP_SUCCESS (0).
 * - NEVER forwards anything to host init (blocks ctl.start=bootanim, sys.powerctl,
 *   persist.* mutations with 100% physical isolation).
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#define PROP_SOCK_PATH "/dev/socket/property_service"
#define PROP_MSG_SETPROP2 0x00020001U

static int read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

int main(void) {
    unlink(PROP_SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        fprintf(stderr, "[oneos-prop-sink] socket failed: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, PROP_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[oneos-prop-sink] bind failed: %s\n", strerror(errno));
        close(srv);
        return 2;
    }
    chmod(PROP_SOCK_PATH, 0666);
    const char *se_ctx = "u:object_r:property_socket:s0";
    setxattr(PROP_SOCK_PATH, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0);

    if (listen(srv, 32) < 0) {
        fprintf(stderr, "[oneos-prop-sink] listen failed: %s\n", strerror(errno));
        close(srv);
        return 3;
    }
    fprintf(stderr, "[oneos-prop-sink] listening on %s (sandboxed sink)\n", PROP_SOCK_PATH);
    fflush(stderr);

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        uint32_t cmd = 0;
        if (read_exact(c, &cmd, sizeof(cmd)) == 0 && cmd == PROP_MSG_SETPROP2) {
            uint32_t nlen = 0, vlen = 0;
            char name[128] = {0}, val[128] = {0};
            if (read_exact(c, &nlen, 4) == 0 && nlen < sizeof(name) &&
                read_exact(c, name, nlen) == 0 &&
                read_exact(c, &vlen, 4) == 0 && vlen < sizeof(val) &&
                read_exact(c, val, vlen) == 0) {
                fprintf(stderr, "[oneos-prop-sink] absorbed setprop %s=%s\n", name, val);
                fflush(stderr);
            }
        }
        uint32_t ok = 0; /* PROP_SUCCESS */
        (void)write(c, &ok, sizeof(ok));
        close(c);
    }
    close(srv);
    return 0;
}
