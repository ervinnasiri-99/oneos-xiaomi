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

# Detect guest Android SDK level to support both SDK 36 (AOSP 16 / OxygenOS 16)
# and SDK 37+ (PixelOS 17 / LineageOS 24 / ColorOS 17 / One UI 9.5 / Nothing OS 5 / Evolution X 17)
GUEST_SDK=$(grep -m1 '^ro\.build\.version\.sdk=' "$ROOTFS/system/build.prop" 2>/dev/null | cut -d= -f2 | tr -d '\r' || echo 36)
echo "GUEST_SDK=${GUEST_SDK:-36}"

# Build APEX extraction list:
# - SDK 36: essential framework/connectivity/media APEXes matching host SDK 36
# - SDK 37+: auto-discover ALL system APEXes so Android 17/18 BOOTCLASSPATH & SystemServiceRegistry
#   have every single new module (telephonycore, npumanager, webapp, uwb, profiling, art, etc.)!
_TMP_MNT="$GAPEX/.tmp_mnt"
mkdir -p "$_TMP_MNT"

unpack_one_apex() {
    _src="$1"
    _apex_name="$2"
    _is_capex="$3"
    _payload="$GAPEX/${_apex_name}.payload.img"
    _dir="$GAPEX/${_apex_name}"
    if [ -f "$_dir/.unpacked_v2" ]; then
        echo "APEX OVERLAY READY: $_apex_name -> $_dir (cached)"
        return 0
    fi
    if [ -f "$_dir/.unpacked" ]; then
        chcon -R u:object_r:system_file:s0 "$_dir" 2>/dev/null || true
        touch "$_dir/.unpacked_v2"
        echo "APEX OVERLAY READY: $_apex_name -> $_dir (relabeled)"
        return 0
    fi
    if awk -v p="$_dir" '$5 == p' /proc/self/mountinfo | grep -q .; then
        "$BB" umount "$_dir" 2>/dev/null || "$BB" umount -l "$_dir" 2>/dev/null || true
    fi
    rm -rf "$_dir" "$_payload.tmp" "$_payload.orig.apex"
    mkdir -p "$_dir"
    if [ ! -s "$_payload" ]; then
        echo "Extracting APEX payload: $_apex_name (from $(basename "$_src"))"
        if [ "$_is_capex" = "0" ]; then
            "$BB" unzip -p "$_src" apex_payload.img > "$_payload.tmp" 2>/dev/null || true
        fi
        if [ ! -s "$_payload.tmp" ]; then
            "$BB" unzip -p "$_src" original_apex > "$_payload.orig.apex" 2>/dev/null || true
            if [ -s "$_payload.orig.apex" ]; then
                "$BB" unzip -p "$_payload.orig.apex" apex_payload.img > "$_payload.tmp" 2>/dev/null || true
            fi
            rm -f "$_payload.orig.apex"
        fi
        if [ -s "$_payload.tmp" ]; then
            mv -f "$_payload.tmp" "$_payload"
        else
            rm -f "$_payload.tmp"
            rmdir "$_dir" 2>/dev/null || true
            echo "APEX SKIP (no payload): $_apex_name"
            return 0
        fi
    fi
    _tloop=$("$BB" losetup -f)
    "$BB" losetup -r "$_tloop" "$_payload"
    if "$BB" mount -t ext4 -o ro "$_tloop" "$_TMP_MNT" 2>/dev/null || "$BB" mount -t erofs -o ro "$_tloop" "$_TMP_MNT" 2>/dev/null; then
        "$BB" cp -a "$_TMP_MNT/." "$_dir/"
        chcon -R u:object_r:system_file:s0 "$_dir" 2>/dev/null || true
        touch "$_dir/.unpacked" "$_dir/.unpacked_v2"
        "$BB" umount "$_TMP_MNT" 2>/dev/null || "$BB" umount -l "$_TMP_MNT" 2>/dev/null || true
    else
        echo "APEX WARN: failed to mount payload for $_apex_name"
        rm -rf "$_dir"
    fi
    "$BB" losetup -d "$_tloop" 2>/dev/null || true
    rm -f "$_payload"
    [ -f "$_dir/.unpacked_v2" ] && echo "APEX OVERLAY READY: $_apex_name -> $_dir (unpacked dir)"
}

if [ "${GUEST_SDK:-36}" -ge 37 ] 2>/dev/null; then
    for _src in "$ROOTFS/system/apex"/*.apex "$ROOTFS/system/apex"/*.capex; do
        [ -f "$_src" ] || continue
        _bn=$(basename "$_src")
        case "$_bn" in
            *.capex) _base="${_bn%.capex}"; _cap=1 ;;
            *_compressed.apex) _base="${_bn%_compressed.apex}"; _cap=1 ;;
            *.apex)  _base="${_bn%.apex}";  _cap=0 ;;
            *) continue ;;
        esac
        _base="${_base%_tplus}"
        # Skip massive VNDK/compos/microdroid/test APEXes that aren't part of Android framework boot
        case "$_base" in
            *vndk*|*compos*|*microdroid*|*testing*|*tzdata*) continue ;;
        esac
        # Normalize com.google.android.<x> -> com.android.<x> (exact apexd mount name)
        _mount_name="$_base"
        case "$_base" in
            com.google.android.*)
                _mount_name="com.android.${_base#com.google.android.}"
                ;;
        esac
        unpack_one_apex "$_src" "$_mount_name" "$_cap"
    done
else
    for short_name in i18n nfcservices tethering permission cellbroadcast mediaprovider extservices wifi bt; do
        apex_name="com.android.${short_name}"
        _src=""
        _is_capex=0
        for prefix in "com.android.${short_name}" "com.google.android.${short_name}"; do
            if [ -f "$ROOTFS/system/apex/${prefix}.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}.apex"
                _is_capex=0
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}.capex" ]; then
                _src="$ROOTFS/system/apex/${prefix}.capex"
                _is_capex=1
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}_compressed.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}_compressed.apex"
                _is_capex=1
                break
            elif [ -f "$ROOTFS/system/apex/${prefix}_tplus_compressed.apex" ]; then
                _src="$ROOTFS/system/apex/${prefix}_tplus_compressed.apex"
                _is_capex=1
                break
            fi
        done
        [ -n "$_src" ] && unpack_one_apex "$_src" "$apex_name" "$_is_capex"
    done
fi
rmdir "$_TMP_MNT" 2>/dev/null || true

# Minimal isolated guest /data hierarchy
for d in local local/tmp system system/environ misc user user/0 user_de user_de/0 app media media/0 anr; do
    no_symlink "$GDATA/$d"
    mkdir -p "$GDATA/$d"
done

echo "GUEST PREPARED: guest=$GUEST rootfs=$ROOTFS (ro)"
