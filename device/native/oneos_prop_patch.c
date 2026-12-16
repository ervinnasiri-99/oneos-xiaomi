/*
 * oneos_prop_patch.c — Private Guest Bionic Property-Area Patcher (ErvinOS)
 *
 * Patches property values strictly inside a PRIVATE COPY of a Bionic
 * /dev/__properties__/u:object_r:*_prop:s0 file (never touches host /dev/__properties__!).
 *
 * This lets SDK 37/38 guest ROMs (PixelOS 17, ColorOS 17, One UI 9.5, Nothing OS 5,
 * LineageOS 24, Evolution X 17, OriginOS 7, HyperOS 4, Android 18) run natively on
 * an Android 16 (SDK 36) host with ZERO host property mutations!
 *
 * Usage:
 *   oneos-prop-patch <private_prop_area_file> <key=value> [key=value ...]
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROP_VALUE_MAX 92
#define PROP_AREA_MAGIC 0x504f5250U /* "PROP" */

/* Bionic prop_info layout:
 *   +0x00 : uint32_t serial   (bits 31..24 = value length, bits 23..0 = even counter)
 *   +0x04 : char value[92]    (null-terminated string, len <= 91)
 *   +0x60 : char name[...]    (null-terminated property key)
 */
static int patch_prop_in_area(uint8_t *buf, size_t size, const char *key, const char *val) {
    size_t klen = strlen(key);
    size_t vlen = strlen(val);
    if (klen == 0 || vlen >= PROP_VALUE_MAX) return 0;

    int patched = 0;
    /* Scan for exact "\0<key>\0" or prop_info header at offset - 96 */
    for (size_t pos = 96; pos + klen + 1 <= size; pos++) {
        if (buf[pos] != (uint8_t)key[0]) continue;
        if (memcmp(buf + pos, key, klen + 1) != 0) continue;

        /* Candidate prop_info starts at pos - 96 (4-byte aligned) */
        size_t info_off = pos - 96;
        if ((info_off & 3U) != 0) continue;

        uint32_t serial = 0;
        memcpy(&serial, buf + info_off, sizeof(serial));
        uint32_t old_len = serial >> 24;
        if (old_len >= PROP_VALUE_MAX) continue;
        /* Verify value[old_len] == '\0' and value[0..old_len-1] has no NUL */
        const uint8_t *old_val = buf + info_off + 4;
        if (old_val[old_len] != 0) continue;
        int valid = 1;
        for (uint32_t i = 0; i < old_len; i++) {
            if (old_val[i] == 0) { valid = 0; break; }
        }
        if (!valid) continue;

        /* Safe in-place update inside our private copy */
        memset(buf + info_off + 4, 0, PROP_VALUE_MAX);
        memcpy(buf + info_off + 4, val, vlen);
        uint32_t counter = ((serial & 0x00ffffffU) + 2U) & 0x00fffffeU;
        uint32_t new_serial = ((uint32_t)vlen << 24) | counter;
        memcpy(buf + info_off, &new_serial, sizeof(new_serial));
        patched++;
    }
    return patched;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <prop_file> <key=value>...\n", argv[0]);
        return 1;
    }
    const char *path = argv[1];
    /* Safety guardrail: NEVER modify real host /dev/__properties__/ directly */
    if (strncmp(path, "/dev/__properties__", 19) == 0) {
        fprintf(stderr, "REFUSED: never patch live host /dev/__properties__\n");
        return 2;
    }

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", path, strerror(errno));
        return 3;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 128) {
        close(fd);
        return 4;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) {
        close(fd);
        return 5;
    }
    uint32_t magic = 0;
    memcpy(&magic, buf + 8, sizeof(magic));
    if (magic != PROP_AREA_MAGIC) {
        fprintf(stderr, "WARN: %s magic=0x%08x (expected 0x%08x)\n", path, magic, PROP_AREA_MAGIC);
    }

    for (int i = 2; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        if (!eq || eq == argv[i]) continue;
        size_t klen = (size_t)(eq - argv[i]);
        if (klen >= 128) continue;
        char key[128];
        memcpy(key, argv[i], klen);
        key[klen] = '\0';
        const char *val = eq + 1;
        int n = patch_prop_in_area(buf, sz, key, val);
        if (n > 0) {
            fprintf(stderr, "[oneos-prop-patch] %s: %s=%s (hits=%d)\n", path, key, val, n);
        }
    }
    msync(buf, sz, MS_SYNC);
    munmap(buf, sz);
    close(fd);
    return 0;
}
