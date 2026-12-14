#!/system/bin/sh
# Prepares a read-only loop-mounted guest system image, isolated guest /data,
# and guest-specific APEX payload overlays (e.g. com.android.i18n) strictly
# inside /data/adb/oneos-mi/guests/<guest>/.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp16}"
GDIR="$BASE/guests/$GUEST"
IMG="$GDIR/system.img"
ROOTFS="$GDIR/rootfs"
GDATA="$GDIR/data"
GAPEX="$GDIR/apex"
LOOPS_FILE="$BASE/run/guest.loops"

/system/bin/sh "$BASE/bin/preflight.sh"

no_symlink() {
    _p="$1"
    [ ! -L "$_p" ] || { echo "ERROR: symlink forbidden at $_p" >&2; exit 3; }
}

mount_ro_img() {
    _img="$1"
    _mnt="$2"
    if awk -v p="$_mnt" '$5 == p' /proc/self/mountinfo | grep -q .; then
        return 0
    fi
    _loop=$("$BB" losetup -f)
    "$BB" losetup -r "$_loop" "$_img"
    echo "$_loop" >> "$LOOPS_FILE"
    if ! "$BB" mount -t ext4 -o ro "$_loop" "$_mnt" 2>/dev/null; then
        if ! "$BB" mount -t erofs -o ro "$_loop" "$_mnt" 2>/dev/null; then
            "$BB" losetup -d "$_loop" 2>/dev/null || true
            echo "ERROR: failed to mount $_img as ro ext4 or erofs" >&2
            return 1
        fi
    fi
    return 0
}

no_symlink "$GDIR"
no_symlink "$ROOTFS"
no_symlink "$GDATA"
no_symlink "$GAPEX"

if [ ! -f "$IMG" ]; then
    echo "ERROR: guest image not found at $IMG" >&2
    exit 10
fi

mkdir -p "$ROOTFS" "$GDATA" "$GAPEX" "$BASE/run" "$BASE/logs"
chmod 0771 "$GDATA"
touch "$LOOPS_FILE"

if ! awk -v p="$ROOTFS" '$5 == p' /proc/self/mountinfo | grep -q .; then
    chmod 0755 "$ROOTFS"
    mount_ro_img "$IMG" "$ROOTFS"
fi

# Extract & mount required AOSP 16 APEX payloads (.apex or compressed .capex)
for apex_name in com.android.i18n com.android.nfcservices com.android.tethering com.android.permission com.android.cellbroadcast com.android.mediaprovider com.android.extservices com.android.wifi com.android.bt; do
    _apex_file="$ROOTFS/system/apex/${apex_name}.apex"
    _capex_file="$ROOTFS/system/apex/${apex_name}.capex"
    _payload="$GAPEX/${apex_name}.payload.img"
    _mnt="$GAPEX/${apex_name}"
    if [ -f "$_apex_file" ] || [ -f "$_capex_file" ]; then
        mkdir -p "$_mnt"
        if [ ! -f "$_payload" ]; then
            echo "Extracting APEX payload: $apex_name"
            if [ -f "$_apex_file" ]; then
                "$BB" unzip -p "$_apex_file" apex_payload.img > "$_payload.tmp"
            else
                "$BB" unzip -p "$_capex_file" original_apex > "$_payload.orig.apex"
                "$BB" unzip -p "$_payload.orig.apex" apex_payload.img > "$_payload.tmp"
                rm -f "$_payload.orig.apex"
            fi
            mv -f "$_payload.tmp" "$_payload"
        fi
        mount_ro_img "$_payload" "$_mnt"
        echo "APEX OVERLAY READY: $apex_name -> $_mnt (ro)"
    fi
done

# Minimal isolated guest /data hierarchy
for d in local local/tmp system system/environ misc user user/0 user_de user_de/0 app media media/0 anr; do
    no_symlink "$GDATA/$d"
    mkdir -p "$GDATA/$d"
done

echo "GUEST PREPARED: guest=$GUEST rootfs=$ROOTFS (ro)"
