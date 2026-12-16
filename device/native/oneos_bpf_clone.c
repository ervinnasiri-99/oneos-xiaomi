/*
 * oneos_bpf_clone.c
 *
 * Clones pinned BPF map schemas and read-only prog pins from host /sys/fs/bpf
 * into a fresh, private guest bpffs mount inside the container's mount namespace.
 *
 * Pipeline (zero SELinux policy patches, zero host mutation):
 *   1. (ksu)       oneos-bpf-clone --dump /sys/fs/bpf > spec.txt
 *                  Reads host map metadata (type, key_size, value_size, max_entries, flags)
 *                  read-only, never locks or mutates host maps.
 *   2. (bpfloader) cd $ROOTFS/sys/fs/bpf && runcon u:r:bpfloader:s0 oneos-bpf-clone --apply /sys/fs/bpf < spec.txt
 *                  Creates empty maps in u:r:bpfloader:s0 so system_server gets full
 *                  { map_read map_write } access under SELinux Enforcing!
 *   3. (ksu)       oneos-bpf-clone --fixattrs /sys/fs/bpf $ROOTFS/sys/fs/bpf
 *                  Restores exact uid/gid/mode/security.selinux labels on the guest bpffs.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char *SUBDIRS[] = {
    "",
    "netd_shared",
    "netd_readonly",
    "net_shared",
    "net_private",
    "tethering",
    "loader",
    "memevents",
    "uprobestats",
    NULL
};

static int sys_bpf(enum bpf_cmd cmd, union bpf_attr *attr, unsigned int size) {
    return (int)syscall(__NR_bpf, cmd, attr, size);
}

static void copy_attrs(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) == 0) {
        (void)chown(dst, st.st_uid, st.st_gid);
        (void)chmod(dst, st.st_mode & 07777);
    }
    char ctx[256];
    ssize_t len = getxattr(src, "security.selinux", ctx, sizeof(ctx) - 1);
    if (len > 0) {
        ctx[len] = '\0';
        (void)setxattr(dst, "security.selinux", ctx, (size_t)len, 0);
    }
}

static void dump_dir(const char *src_root, const char *sub) {
    char sdir[512];
    if (sub[0]) {
        snprintf(sdir, sizeof(sdir), "%s/%s", src_root, sub);
    } else {
        snprintf(sdir, sizeof(sdir), "%s", src_root);
    }
    struct stat st;
    if (stat(sdir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    if (sub[0]) {
        printf("D %s\n", sub);
    }

    DIR *dp = opendir(sdir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char spath[768], rel[512];
        snprintf(spath, sizeof(spath), "%s/%s", sdir, de->d_name);
        if (sub[0]) {
            snprintf(rel, sizeof(rel), "%s/%s", sub, de->d_name);
        } else {
            snprintf(rel, sizeof(rel), "%s", de->d_name);
        }
        struct stat est;
        if (lstat(spath, &est) != 0) continue;
        if (S_ISDIR(est.st_mode)) {
            printf("D %s\n", rel);
            continue;
        }
        if (strncmp(de->d_name, "map_", 4) == 0) {
            union bpf_attr attr;
            memset(&attr, 0, sizeof(attr));
            attr.pathname = (uint64_t)(uintptr_t)spath;
            attr.file_flags = BPF_F_RDONLY;
            int fd = sys_bpf(BPF_OBJ_GET, &attr, sizeof(attr));
            if (fd < 0) {
                attr.file_flags = 0;
                fd = sys_bpf(BPF_OBJ_GET, &attr, sizeof(attr));
            }
            if (fd < 0) continue;
            struct bpf_map_info info;
            memset(&info, 0, sizeof(info));
            memset(&attr, 0, sizeof(attr));
            attr.info.bpf_fd = (uint32_t)fd;
            attr.info.info_len = sizeof(info);
            attr.info.info = (uint64_t)(uintptr_t)&info;
            if (sys_bpf(BPF_OBJ_GET_INFO_BY_FD, &attr, sizeof(attr)) == 0) {
                printf("M %u %u %u %u %u %s\n",
                       info.type, info.key_size, info.value_size,
                       info.max_entries, info.map_flags, rel);
            }
            close(fd);
        } else if (strncmp(de->d_name, "prog_", 5) == 0) {
            printf("P %s\n", rel);
        }
    }
    closedir(dp);
}

static int do_dump(const char *src_root) {
    for (int i = 0; SUBDIRS[i]; i++) {
        dump_dir(src_root, SUBDIRS[i]);
    }
    return 0;
}

static int do_apply(const char *src_root, int a17_compat) {
    char line[1024];
    int ok = 0, skip = 0;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (line[0] == 'D' && line[1] == ' ') {
            (void)mkdir(line + 2, 0777);
        } else if (line[0] == 'M' && line[1] == ' ') {
            unsigned int type = 0, ks = 0, vs = 0, me = 0, flags = 0;
            char rel[512];
            if (sscanf(line + 2, "%u %u %u %u %u %511s", &type, &ks, &vs, &me, &flags, rel) != 6) {
                skip++;
                continue;
            }
            if (a17_compat && strcmp(rel, "netd_shared/map_netd_ingress_discard_map") == 0 && vs == 4) {
                vs = 8; /* Android 17 IngressDiscardValue = { uint32_t iif1, iif2 } = 8 bytes */
            }
            union bpf_attr attr;
            memset(&attr, 0, sizeof(attr));
            attr.map_type = type;
            attr.key_size = ks;
            attr.value_size = vs;
            attr.max_entries = me;
            attr.map_flags = flags & ~(uint32_t)(BPF_F_RDONLY_PROG | BPF_F_WRONLY_PROG);
            int fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof(attr));
            if (fd < 0 && attr.map_flags != 0) {
                attr.map_flags = (flags & BPF_F_NO_PREALLOC);
                fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof(attr));
            }
            if (fd < 0) {
                skip++;
                continue;
            }
            memset(&attr, 0, sizeof(attr));
            attr.pathname = (uint64_t)(uintptr_t)rel;
            attr.bpf_fd = (uint32_t)fd;
            int rc = sys_bpf(BPF_OBJ_PIN, &attr, sizeof(attr));
            close(fd);
            if (rc == 0) ok++; else skip++;
        } else if (line[0] == 'P' && line[1] == ' ') {
            const char *rel = line + 2;
            char spath[768];
            snprintf(spath, sizeof(spath), "%s/%s", src_root, rel);
            union bpf_attr attr;
            memset(&attr, 0, sizeof(attr));
            attr.pathname = (uint64_t)(uintptr_t)spath;
            attr.file_flags = BPF_F_RDONLY;
            int fd = sys_bpf(BPF_OBJ_GET, &attr, sizeof(attr));
            if (fd < 0) {
                attr.file_flags = 0;
                fd = sys_bpf(BPF_OBJ_GET, &attr, sizeof(attr));
            }
            if (fd < 0) {
                skip++;
                continue;
            }
            memset(&attr, 0, sizeof(attr));
            attr.pathname = (uint64_t)(uintptr_t)rel;
            attr.bpf_fd = (uint32_t)fd;
            int rc = sys_bpf(BPF_OBJ_PIN, &attr, sizeof(attr));
            close(fd);
            if (rc == 0) ok++; else skip++;
        }
    }

    /* Ensure Android 17 (SDK 37+) netd_shared BPF maps exist inside the private guest bpffs
     * (host bpffs is 100% untouched; needed when host tethering module schema differs from guest). */
    static const struct {
        const char *rel;
        uint32_t type;
        uint32_t ks;
        uint32_t vs;
        uint32_t me;
    } kA17ExtraMaps[] = {
        { "netd_shared/map_netd_uid_permission_map",                  BPF_MAP_TYPE_HASH,  4, 1, 5000 },
        { "netd_shared/map_netd_local_net_blocked_uid_map",           BPF_MAP_TYPE_HASH,  4, 1, 1000 },
        { "netd_shared/map_netd_l4s_accecn_enabled_map",              BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_local_net_note_op_enabled_map",       BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_loopback_access_metrics_enabled_map", BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_loopback_checks_enabled_map",         BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_permission_propagation_enabled_map",  BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_uid_migration_enabled_map",           BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { "netd_shared/map_netd_loopback_access_ringbuf",             27 /* BPF_MAP_TYPE_RINGBUF */, 0, 0, 4096 },
    };
    struct stat est;
    for (size_t i = 0; i < sizeof(kA17ExtraMaps) / sizeof(kA17ExtraMaps[0]); i++) {
        if (stat(kA17ExtraMaps[i].rel, &est) == 0) continue;
        union bpf_attr attr;
        memset(&attr, 0, sizeof(attr));
        attr.map_type    = kA17ExtraMaps[i].type;
        attr.key_size    = kA17ExtraMaps[i].ks;
        attr.value_size  = kA17ExtraMaps[i].vs;
        attr.max_entries = kA17ExtraMaps[i].me;
        int fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof(attr));
        if (fd < 0) continue;
        memset(&attr, 0, sizeof(attr));
        attr.pathname = (uint64_t)(uintptr_t)kA17ExtraMaps[i].rel;
        attr.bpf_fd   = (uint32_t)fd;
        if (sys_bpf(BPF_OBJ_PIN, &attr, sizeof(attr)) == 0) ok++;
        close(fd);
    }

    fprintf(stderr, "oneos-bpf-clone: applied=%d skipped=%d\n", ok, skip);
    return 0;
}

static void fixattrs_dir(const char *src_root, const char *dst_root, const char *sub) {
    char sdir[512], ddir[512];
    if (sub[0]) {
        snprintf(sdir, sizeof(sdir), "%s/%s", src_root, sub);
        snprintf(ddir, sizeof(ddir), "%s/%s", dst_root, sub);
    } else {
        snprintf(sdir, sizeof(sdir), "%s", src_root);
        snprintf(ddir, sizeof(ddir), "%s", dst_root);
    }
    struct stat st;
    if (stat(ddir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    copy_attrs(sdir, ddir);

    DIR *dp = opendir(ddir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char spath[768], dpath[768];
        snprintf(spath, sizeof(spath), "%s/%s", sdir, de->d_name);
        snprintf(dpath, sizeof(dpath), "%s/%s", ddir, de->d_name);
        struct stat sst;
        if (stat(spath, &sst) == 0) {
            copy_attrs(spath, dpath);
        } else {
            char fallback[768];
            snprintf(fallback, sizeof(fallback), "%s/map_netd_uid_owner_map", sdir);
            if (stat(fallback, &sst) == 0) {
                copy_attrs(fallback, dpath);
            } else {
                copy_attrs(sdir, dpath);
            }
        }
    }
    closedir(dp);
}

static int do_fixattrs(const char *src_root, const char *dst_root) {
    for (int i = 0; SUBDIRS[i]; i++) {
        fixattrs_dir(src_root, dst_root, SUBDIRS[i]);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--dump") == 0) {
        return do_dump(argv[2]);
    }
    if (argc == 3 && strcmp(argv[1], "--apply") == 0) {
        return do_apply(argv[2], 0);
    }
    if (argc == 4 && strcmp(argv[1], "--apply") == 0 && strcmp(argv[3], "--a17") == 0) {
        return do_apply(argv[2], 1);
    }
    if (argc == 4 && strcmp(argv[1], "--fixattrs") == 0) {
        return do_fixattrs(argv[2], argv[3]);
    }
    fprintf(stderr, "usage: %s --dump <src> | --apply <src> | --fixattrs <src> <dst>\n", argv[0]);
    return 2;
}
