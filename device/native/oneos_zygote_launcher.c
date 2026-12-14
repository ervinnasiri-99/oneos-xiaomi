/*
 * oneos-zygote-launcher — Minimal Android init socket-handoff shim for
 * launching AOSP 16 app_process64 (--zygote --start-system-server) strictly
 * inside an isolated /dev/socket tmpfs + isolated binderfs container.
 *
 * Never touches host /dev/socket/zygote or host HyperOS 3 zygote.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int create_unix_socket(const char *name, mode_t mode) {
    char path[128];
    snprintf(path, sizeof(path), "/dev/socket/%s", name);
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "[oneos-zygote] socket(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[oneos-zygote] bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    chmod(path, mode);
    chown(path, 0, 1000); /* root:system */

    if (listen(fd, 8) < 0) {
        fprintf(stderr, "[oneos-zygote] listen(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }

    /* Ensure FD survives execv into app_process64 */
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    }

    char env_key[96];
    char env_val[32];
    snprintf(env_key, sizeof(env_key), "ANDROID_SOCKET_%s", name);
    snprintf(env_val, sizeof(env_val), "%d", fd);
    setenv(env_key, env_val, 1);
    fprintf(stderr, "[oneos-zygote] created %s -> %s=%s\n", path, env_key, env_val);
    return fd;
}

int main(void) {
    /* Put zygote + forked system_server into their own session/pgid for clean group kill */
    setsid();

    if (create_unix_socket("zygote", 0660) < 0) return 1;
    if (create_unix_socket("usap_pool_primary", 0660) < 0) return 2;

    char *argv[] = {
        "/system/bin/app_process64",
        "-Xzygote",
        "/system/bin",
        "--zygote",
        "--start-system-server",
        "--socket-name=zygote",
        NULL
    };
    fprintf(stderr, "[oneos-zygote] execv /system/bin/app_process64 ...\n");
    fflush(stderr);
    execv(argv[0], argv);
    fprintf(stderr, "[oneos-zygote] FATAL: execv failed: %s\n", strerror(errno));
    return 127;
}
