#!/system/bin/sh
# oneos-xiaomi preflight safety gate (strictly read-only).
# Refuses execution before any state change if any invariant is violated.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
RP="/data/adb/ksu/bin/resetprop"

refuse() {
    echo "PREFLIGHT REFUSED: $*" >&2
    exit 2
}

[ "$(id -u 2>/dev/null || echo 1)" = "0" ] || refuse "root required"
[ -x "$BB" ] || refuse "KernelSU busybox missing at $BB"
[ -x "$RP" ] || refuse "KernelSU resetprop missing at $RP"
[ -c /dev/binderfs/binder-control ] || refuse "/dev/binderfs/binder-control unavailable"

# Verify required BusyBox applets
APPLETS=" $("$BB" --list 2>/dev/null | tr '\n' ' ') "
for a in sh mount umount losetup unshare nsenter pivot_root setsid awk grep sed; do
    case "$APPLETS" in
        *" $a "*) ;;
        *) refuse "busybox missing applet: $a" ;;
    esac
done

# Verify single-directory containment (no symlinks on base path)
if [ -L "$BASE" ]; then
    refuse "$BASE must not be a symlink"
fi
for sub in bin guests run logs; do
    if [ -L "$BASE/$sub" ]; then
        refuse "$BASE/$sub must not be a symlink"
    fi
done

# Verify mount namespace support
"$BB" unshare -m /system/bin/sh -c 'exit 0' 2>/dev/null || refuse "mount namespace (unshare -m) failed"

echo "PREFLIGHT OK: root=0 busybox=ok resetprop=ok binderfs=ok mount_ns=ok"
