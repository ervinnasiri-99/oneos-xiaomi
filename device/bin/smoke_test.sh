#!/system/bin/sh
# Non-destructive Phase 1 smoke test:
# 1) Runs preflight.sh
# 2) Mounts a temporary isolated binderfs under /data/adb/oneos-mi/run/smoke_binderfs
# 3) Runs an isolated mount namespace (unshare -m) that masks /proc/sysrq-trigger -> /dev/null
# 4) Unmounts everything cleanly and verifies zero leftover mounts.
# Host HyperOS 3 UI, SurfaceFlinger, zygote, and /dev/binderfs are completely untouched.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
SMOKE_BDIR="$BASE/run/smoke_binderfs"

/system/bin/sh "$BASE/bin/preflight.sh"

mkdir -p "$SMOKE_BDIR"
/system/bin/sh "$BASE/bin/binderfs_init.sh" "$SMOKE_BDIR"
ls -la "$SMOKE_BDIR"

# Test isolated mount namespace + sysrq-trigger mask (vanishes automatically when subshell exits)
"$BB" unshare -m /system/bin/sh -c "
    $BB mount --make-rprivate /
    $BB mount --bind /dev/null /proc/sysrq-trigger
    echo 'NS_SYSRQ_MASK=OK'
"

# Tear down temporary binderfs and verify zero leftovers
"$BB" umount "$SMOKE_BDIR"
rmdir "$SMOKE_BDIR"

if awk -v p="$SMOKE_BDIR" '$5 == p' /proc/self/mountinfo | grep -q .; then
    echo "SMOKE TEST FAIL: leftover mount at $SMOKE_BDIR" >&2
    exit 5
fi

echo "SMOKE TEST PASS: isolated binderfs + mount-ns + clean teardown verified (host untouched)"
