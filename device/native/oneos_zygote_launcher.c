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
#include <sys/xattr.h>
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
    /* Label socket so SELinux Enforcing allows u:r:system_server:s0 to connect */
    const char *se_ctx = "u:object_r:zygote_socket:s0";
    setxattr(path, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0);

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
    /* Do NOT call setsid(): ZygoteInit.main() calls Os.setpgid(0, 0), which returns
     * EPERM if the process is already a session leader. ZygoteInit creates its own
     * process group automatically so `kill -KILL -$ZYG_PID` still reaps the whole group. */

    /* Android Zygote FileDescriptorTable::Create aborts if stdout/stderr point to a
     * regular file (like zygote.log) or if unexpected FDs are open. Redirect 0/1/2
     * to /dev/null and close all FDs >= 3 before creating the zygote sockets! */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
    for (int fd = 3; fd < 1024; fd++) {
        close(fd);
    }

    if (create_unix_socket("zygote", 0666) < 0) return 1;
    if (create_unix_socket("usap_pool_primary", 0666) < 0) return 2;
    /* Route zygote_secondary -> zygote so 64_32 SystemServer handshake answers immediately */
    unlink("/dev/socket/zygote_secondary");
    symlink("/dev/socket/zygote", "/dev/socket/zygote_secondary");

    char *argv[] = {
        "/system/bin/app_process64",
        "-Xzygote",
        "/system/bin",
        "--zygote",
        "--start-system-server",
        "--socket-name=zygote",
        "--abi-list=arm64-v8a,armeabi-v7a,armeabi",
        NULL
    };
    execv(argv[0], argv);
    return 127;
}
