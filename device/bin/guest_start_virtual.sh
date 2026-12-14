#!/system/bin/sh
# Phase 1 Isolated AOSP 16 Container Boot Test (Virtual / Headless mode).
# - Strictly isolated under /data/adb/oneos-mi/ (mount-ns + pivot_root + separate binderfs).
# - Host HyperOS 3 UI, SurfaceFlinger, zygote, vold, gatekeeper, SELinux, and persist.* props
#   are 100% UNTOUCHED.
# - Never invokes reboot.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp16}"
TIMEOUT="${ONEOS_TIMEOUT:-30}"
GDIR="$BASE/guests/$GUEST"
ROOTFS="$GDIR/rootfs"
GDATA="$GDIR/data"
BDIR="$BASE/run/binderfs"
LOG="$BASE/logs/virtual-${GUEST}.log"

/system/bin/sh "$BASE/bin/preflight.sh"
/system/bin/sh "$BASE/bin/binderfs_init.sh" "$BDIR"
/system/bin/sh "$BASE/bin/guest_prepare.sh"

chmod 0666 "$BDIR/binder" "$BDIR/hwbinder" "$BDIR/vndbinder" 2>/dev/null || true
mkdir -p "$GDATA/oneos_bin" "$GDATA/system/environ" "$GDATA/local/tmp" "$BASE/logs"
cp -f "$BB" "$GDATA/oneos_bin/busybox"
chmod 0755 "$GDATA/oneos_bin/busybox"
for helper in oneos-headless-composer3 oneos-zygote-launcher; do
    if [ -x "$BASE/bin/$helper" ]; then
        cp -f "$BASE/bin/$helper" "$GDATA/oneos_bin/$helper"
        chmod 0755 "$GDATA/oneos_bin/$helper"
    fi
done

echo "[$(date '+%F %T')] Phase 1 isolated AOSP 16 pivot_root test: guest=$GUEST" > "$LOG"

set +e
"$BB" unshare -m /system/bin/sh -c "
    set -eu
    BB='$BB'
    ROOTFS='$ROOTFS'
    GDATA='$GDATA'
    BDIR='$BDIR'

    \"\$BB\" mount --make-rprivate /

    # Bind host read-only hardware/APEX layers into guest rootfs (private namespace only)
    for d in vendor vendor_dlkm odm apex linkerconfig; do
        if [ -d \"/\$d\" ] && [ -d \"\$ROOTFS/\$d\" ]; then
            \"\$BB\" mount --rbind \"/\$d\" \"\$ROOTFS/\$d\"
            \"\$BB\" mount --make-rslave \"\$ROOTFS/\$d\" 2>/dev/null || true
        fi
    done

    # Overlay guest-specific APEX payloads (e.g. com.android.i18n) ONLY inside this private namespace
    for ax in '$GDIR/apex'/com.android.*; do
        [ -d \"\$ax\" ] || continue
        ax_name=\$(basename \"\$ax\")
        if [ -d \"\$ROOTFS/apex/\$ax_name\" ]; then
            \"\$BB\" mount --bind \"\$ax\" \"\$ROOTFS/apex/\$ax_name\"
        fi
    done

    # Bind /sys and /dev, shadow /dev/binderfs with ISOLATED binderfs,
    # and shadow /dev/socket with an ISOLATED tmpfs (only logdw bridged; zero access to host zygote/property_service/vold!)
    \"\$BB\" mount --rbind /sys \"\$ROOTFS/sys\"
    \"\$BB\" mount --rbind /dev \"\$ROOTFS/dev\"
    \"\$BB\" mount --bind \"\$BDIR\" \"\$ROOTFS/dev/binderfs\"
    \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/dev/socket\"
    if [ -S /dev/socket/logdw ]; then
        touch \"\$ROOTFS/dev/socket/logdw\"
        \"\$BB\" mount --bind /dev/socket/logdw \"\$ROOTFS/dev/socket/logdw\"
    fi

    # Bind isolated guest /data (never host /data!)
    \"\$BB\" mount --bind \"\$GDATA\" \"\$ROOTFS/data\"

    # Pivot into AOSP 16 rootfs and detach host root completely
    cd \"\$ROOTFS\"
    \"\$BB\" pivot_root . postinstall
    GBB=/data/oneos_bin/busybox
    \"\$GBB\" mount -t proc proc /proc
    \"\$GBB\" mount --bind /dev/null /proc/sysrq-trigger
    \"\$GBB\" umount -l /postinstall
    \"\$GBB\" mount -t tmpfs tmpfs /tmp 2>/dev/null || true

    # Prepare isolated guest /data_mirror, /data/data, dalvik-cache, and /storage
    mkdir -p /data/data /data/user/0 /data/user_de/0 /data/dalvik-cache/arm64 /data/system /data/media/0 /data/misc/profiles/cur /data/misc/profiles/ref
    \"\$GBB\" mount --bind /data/user/0 /data/data 2>/dev/null || true
    \"\$GBB\" mount -t tmpfs tmpfs /data_mirror 2>/dev/null || true
    mkdir -p /data_mirror/data_ce/null/0 /data_mirror/data_de/null/0 /data_mirror/cur_profiles /data_mirror/ref_profiles
    \"\$GBB\" mount --bind /data/user/0 /data_mirror/data_ce/null/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/user_de/0 /data_mirror/data_de/null/0 2>/dev/null || true
    \"\$GBB\" mount -t tmpfs tmpfs /storage 2>/dev/null || true
    mkdir -p /storage/emulated/0
    \"\$GBB\" mount --bind /data/media/0 /storage/emulated/0 2>/dev/null || true

    export PATH=/system/bin:/system/xbin
    export TMPDIR=/data/local/tmp

    echo '=== PIVOTED INSIDE AOSP 16 CONTAINER ==='
    grep -E '^ro\.build\.(display\.id|version\.release|version\.sdk)=' /system/build.prop | head -n 6
    echo \"ROOT_SYSRQ_MASKED=\$(cat /proc/self/mountinfo | grep -c sysrq-trigger || true)\"

    # 1. Start AOSP 16's own servicemanager on isolated binderfs
    /system/bin/servicemanager > /data/local/tmp/sm.log 2>&1 &
    SM_PID=\$!
    sleep 1
    if kill -0 \$SM_PID 2>/dev/null; then
        echo \"AOSP16_SERVICEMANAGER=OK pid=\$SM_PID\"
        timeout 3 /system/bin/service list 2>&1 | head -n 5
    else
        echo 'AOSP16_SERVICEMANAGER=FAILED'
        cat /data/local/tmp/sm.log 2>&1 | head -n 20
    fi

    # 2. Derive AOSP 16 BOOTCLASSPATH & SYSTEMSERVERCLASSPATH
    if [ -x /apex/com.android.sdkext/bin/derive_classpath ]; then
        if /apex/com.android.sdkext/bin/derive_classpath /data/system/environ/classpath > /data/local/tmp/derive.log 2>&1; then
            echo \"AOSP16_DERIVE_CLASSPATH=OK lines=\$(wc -l < /data/system/environ/classpath)\"
            while read -r kw name value; do
                [ \"\$kw\" = export ] && export \"\$name=\$value\"
            done < /data/system/environ/classpath
        else
            echo 'AOSP16_DERIVE_CLASSPATH=WARN'
            head -n 10 /data/local/tmp/derive.log 2>&1
        fi
    fi

    # 3. Verify AOSP 16 ART / dalvikvm64 execution inside isolated container
    if [ -x /apex/com.android.art/bin/dalvikvm64 ]; then
        echo '=== AOSP 16 ART VM PROBE ==='
        timeout 5 /apex/com.android.art/bin/dalvikvm64 -showversion 2>&1 | head -n 4 || true
    fi

    # 4. Safe isolated Graphics Allocator-V2 (DMA-BUF only, zero display touch) + Headless Composer3 + SurfaceFlinger
    ALLOC_PID=""
    if [ -x /vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek ]; then
        /vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek > /data/local/tmp/alloc.log 2>&1 &
        ALLOC_PID=\$!
    fi
    HC3_PID=""
    if [ -x /data/oneos_bin/oneos-headless-composer3 ]; then
        echo '=== AOSP 16 HEADLESS COMPOSER3 + ALLOCATOR ==='
        /data/oneos_bin/oneos-headless-composer3 > /data/local/tmp/hc3.log 2>&1 &
        HC3_PID=\$!
        sleep 1
        kill -0 \$HC3_PID 2>/dev/null && echo \"AOSP16_HC3_ALIVE=1 pid=\$HC3_PID\" || echo 'AOSP16_HC3_ALIVE=0'
        [ -n \"\$ALLOC_PID\" ] && kill -0 \$ALLOC_PID 2>/dev/null && echo \"AOSP16_ALLOC_ALIVE=1 pid=\$ALLOC_PID\" || echo 'AOSP16_ALLOC_ALIVE=0'
    fi

    echo '=== AOSP 16 ISOLATED SURFACEFLINGER ==='
    /system/bin/surfaceflinger > /data/local/tmp/sf.log 2>&1 &
    SF_PID=\$!
    sleep 3
    if kill -0 \$SF_PID 2>/dev/null; then
        echo \"AOSP16_SF_ALIVE=1 pid=\$SF_PID\"
    else
        echo 'AOSP16_SF_ALIVE=0'
    fi

    # 5. Launch isolated AOSP 16 zygote + system_server (10s probe, own PGID for clean group kill)
    ZYG_PID=""
    if [ -x /data/oneos_bin/oneos-zygote-launcher ]; then
        echo '=== AOSP 16 ISOLATED ZYGOTE + SYSTEM_SERVER (10s) ==='
        /data/oneos_bin/oneos-zygote-launcher > /data/local/tmp/zygote.log 2>&1 &
        ZYG_PID=\$!
        sleep 10
        kill -0 \$ZYG_PID 2>/dev/null && echo \"AOSP16_ZYGOTE_ALIVE=1 pid=\$ZYG_PID\" || echo 'AOSP16_ZYGOTE_ALIVE=0'
        echo '=== ISOLATED ZYGOTE LOG ==='
        head -n 25 /data/local/tmp/zygote.log 2>/dev/null || true
    fi

    echo '=== ISOLATED SERVICE LIST ==='
    timeout 3 /system/bin/service list 2>&1 | head -n 40 || true
    echo '=== ISOLATED SF DISPLAYS ==='
    timeout 3 /system/bin/dumpsys SurfaceFlinger --display-id 2>&1 | head -n 10 || true

    # Clean group kill of zygote + forked system_server, then SF/HC3/Alloc/SM
    if [ -n \"\$ZYG_PID\" ]; then
        kill -TERM -\"\$ZYG_PID\" 2>/dev/null || kill -TERM \"\$ZYG_PID\" 2>/dev/null || true
        sleep 0.5
        kill -KILL -\"\$ZYG_PID\" 2>/dev/null || kill -KILL \"\$ZYG_PID\" 2>/dev/null || true
        wait \"\$ZYG_PID\" 2>/dev/null || true
    fi
    kill -TERM \$SF_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -TERM \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -TERM \$ALLOC_PID 2>/dev/null || true
    sleep 0.3
    kill -KILL \$SF_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -KILL \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -KILL \$ALLOC_PID 2>/dev/null || true
    wait \$SF_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && wait \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && wait \$ALLOC_PID 2>/dev/null || true

    # Cleanly terminate guest servicemanager before exiting private namespace
    kill -TERM \$SM_PID 2>/dev/null || true
    sleep 0.3
    kill -KILL \$SM_PID 2>/dev/null || true
    wait \$SM_PID 2>/dev/null || true
    echo '=== AOSP 16 CONTAINER EXITED CLEANLY ==='
" 2>&1 | tee -a "$LOG"
RC=$?
set -e

echo "VIRTUAL_TEST_RC=$RC" | tee -a "$LOG"
