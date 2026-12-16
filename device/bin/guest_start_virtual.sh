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
IPC_DIR="${ONEOS_IPC_DIR:-}"
GDIR="$BASE/guests/$GUEST"
ROOTFS="$GDIR/rootfs"
GDATA="$GDIR/data"
BDIR="$BASE/run/binderfs"
LOG="$BASE/logs/virtual-${GUEST}.log"

/system/bin/sh "$BASE/bin/preflight.sh"
/system/bin/sh "$BASE/bin/binderfs_init.sh" "$BDIR"
/system/bin/sh "$BASE/bin/guest_prepare.sh"

chmod 0666 "$BDIR/binder" "$BDIR/hwbinder" "$BDIR/vndbinder" 2>/dev/null || true
mkdir -p "$GDATA/oneos_bin" "$GDATA/system/environ" "$GDATA/local/tmp" "$BASE/logs" "$BASE/run"
# Prepare an isolated 512 KiB fake FRP block device (loop-backed inside guest data; host /dev/block/* stays 100% hidden!)
FRP_IMG="$GDATA/oneos_frp.img"
if [ ! -f "$FRP_IMG" ]; then
    "$BB" dd if=/dev/zero of="$FRP_IMG" bs=1024 count=512 2>/dev/null || true
fi
FRP_LOOP=$("$BB" losetup -f 2>/dev/null || true)
if [ -n "$FRP_LOOP" ]; then
    if "$BB" losetup "$FRP_LOOP" "$FRP_IMG" 2>/dev/null; then
        echo "$FRP_LOOP" >> "$BASE/run/guest.loops"
    else
        FRP_LOOP=""
    fi
fi
cp -f "$BB" "$GDATA/oneos_bin/busybox"
chmod 0755 "$GDATA/oneos_bin/busybox"
for helper in oneos-headless-composer3 oneos-zygote-launcher oneos-prop-sink oneos-apex-stub oneos-bpf-clone oneos-input-injector oneos-camera-provider oneos-camera-bridge oneos-net-agent.dex; do
    if [ -f "$BASE/bin/$helper" ]; then
        cp -f "$BASE/bin/$helper" "$GDATA/oneos_bin/$helper"
        chmod 0755 "$GDATA/oneos_bin/$helper"
    fi
done

echo "[$(date '+%F %T')] Phase 1 isolated AOSP 16 pivot_root test: guest=$GUEST" > "$LOG"

# Prevent 100s first-boot sleep in DexOptHelper.requestCopyPreoptedFiles (RAM-only, deleted on exit)
/data/adb/ksu/bin/resetprop -n sys.cppreopt finished 2>/dev/null || true

# Prepare isolated kernel cgroup2 strictly for guest processes (0% host risk on teardown)
CGDIR="/sys/fs/cgroup/oneos_guest"
mkdir -p "$CGDIR/system" "$CGDIR/apps" 2>/dev/null || true
chown 1000:1000 "$CGDIR" "$CGDIR/system" "$CGDIR/apps" 2>/dev/null || true
chmod 0775 "$CGDIR" "$CGDIR/system" "$CGDIR/apps" 2>/dev/null || true
echo "$CGDIR" > "$BASE/run/guest.cgroup"

set +e
"$BB" unshare -m /system/bin/sh -c "
    set -eu
    BB='$BB'
    ROOTFS='$ROOTFS'
    GDATA='$GDATA'
    BDIR='$BDIR'
    IPC_DIR='$IPC_DIR'
    FRP_LOOP='$FRP_LOOP'
    CGDIR='$CGDIR'

    # Move ONLY this isolated container shell and all future guest descendants into oneos_guest cgroup
    if [ -w \"\$CGDIR/cgroup.procs\" ]; then
        echo \$\$ > \"\$CGDIR/cgroup.procs\" 2>/dev/null || true
    fi

    \"\$BB\" mount --make-rprivate /

    # Bind host read-only hardware/linker layers into guest rootfs (private namespace only)
    for d in vendor vendor_dlkm odm linkerconfig; do
        if [ -d \"/\$d\" ] && [ -d \"\$ROOTFS/\$d\" ]; then
            \"\$BB\" mount --rbind \"/\$d\" \"\$ROOTFS/\$d\"
            \"\$BB\" mount --make-rslave \"\$ROOTFS/\$d\" 2>/dev/null || true
        fi
    done

    # Build a private guest /apex tmpfs (never mutates host /apex!):
    # bind all host /apex/* entries, then overlay guest-specific APEXes (e.g. com.android.i18n, com.android.nfcservices)
    \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/apex\"
    for hx in /apex/*; do
        [ -d \"\$hx\" ] || continue
        hx_name=\$(basename \"\$hx\")
        mkdir -p \"\$ROOTFS/apex/\$hx_name\"
        \"\$BB\" mount --bind \"\$hx\" \"\$ROOTFS/apex/\$hx_name\"
    done
    for ax in '$GDIR/apex'/com.android.*; do
        [ -d \"\$ax\" ] || continue
        ax_name=\$(basename \"\$ax\")
        if [ \"\$ax_name\" = 'com.android.tethering' ] && [ -d \"\$ROOTFS/apex/com.android.tethering/priv-app\" ] && [ -d \"\$ax/priv-app\" ]; then
            # Keep host tethering javalib/lib64 AND host ServiceConnectivityResources* (matches host Mainline APEX R.string IDs & BPF maps!),
            # and overlay ONLY AOSP Tethering APK + etc (matches AOSP NetworkStack signature + privapp allowlist!)
            \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/apex/com.android.tethering/priv-app\"
            for hres in /apex/com.android.tethering/priv-app/ServiceConnectivityResources*; do
                [ -d \"\$hres\" ] || continue
                hres_name=\$(basename \"\$hres\")
                mkdir -p \"\$ROOTFS/apex/com.android.tethering/priv-app/\$hres_name\"
                \"\$BB\" mount --bind \"\$hres\" \"\$ROOTFS/apex/com.android.tethering/priv-app/\$hres_name\"
            done
            for gteth in \"\$ax/priv-app\"/Tethering* \"\$ax/priv-app\"/InProcessTethering*; do
                [ -d \"\$gteth\" ] || continue
                gteth_name=\$(basename \"\$gteth\")
                mkdir -p \"\$ROOTFS/apex/com.android.tethering/priv-app/\$gteth_name\"
                \"\$BB\" mount --bind \"\$gteth\" \"\$ROOTFS/apex/com.android.tethering/priv-app/\$gteth_name\"
            done
            if [ -d \"\$ax/etc\" ] && [ -d \"\$ROOTFS/apex/com.android.tethering/etc\" ]; then
                \"\$BB\" mount --bind \"\$ax/etc\" \"\$ROOTFS/apex/com.android.tethering/etc\"
            fi
        else
            mkdir -p \"\$ROOTFS/apex/\$ax_name\"
            \"\$BB\" mount --bind \"\$ax\" \"\$ROOTFS/apex/\$ax_name\"
        fi
    done
    # Mask vendorless NfcNciApex.apk strictly inside guest mount-ns so com.android.nfc never crash-loops RescueParty
    if [ -d \"\$ROOTFS/apex/com.android.nfcservices/priv-app\" ]; then
        \"\$BB\" mount -t tmpfs -o size=1M,mode=0755,ro tmpfs \"\$ROOTFS/apex/com.android.nfcservices/priv-app\" 2>/dev/null || true
    fi

    # Bind /sys and /dev, shadow /sys/fs/bpf with a PRIVATE bpffs (cloned map schemas, never locks host maps!),
    # shadow /dev/binderfs with ISOLATED binderfs,
    # and shadow /dev/socket with an ISOLATED tmpfs (only logdw bridged; zero access to host zygote/property_service/vold!)
    \"\$BB\" mount --rbind /sys \"\$ROOTFS/sys\"
    # Trap guest libprocessgroup sub-cgroups strictly inside /sys/fs/cgroup/oneos_guest
    if [ -d \"\$CGDIR\" ] && [ -d \"\$ROOTFS/sys/fs/cgroup\" ]; then
        \"\$BB\" mount --bind \"\$CGDIR\" \"\$ROOTFS/sys/fs/cgroup\" 2>/dev/null || true
    fi
    if \"\$BB\" mount -t bpf bpffs \"\$ROOTFS/sys/fs/bpf\" 2>/dev/null; then
        if [ -x \"\$GDATA/oneos_bin/oneos-bpf-clone\" ]; then
            chcon u:object_r:bpfloader_exec:s0 \"\$GDATA/oneos_bin/oneos-bpf-clone\" 2>/dev/null || true
            \"\$GDATA/oneos_bin/oneos-bpf-clone\" --dump /sys/fs/bpf | (cd \"\$ROOTFS/sys/fs/bpf\" && /system/bin/runcon u:r:bpfloader:s0 \"\$GDATA/oneos_bin/oneos-bpf-clone\" --apply /sys/fs/bpf) || true
            \"\$GDATA/oneos_bin/oneos-bpf-clone\" --fixattrs /sys/fs/bpf \"\$ROOTFS/sys/fs/bpf\" || true
        fi
    fi
    \"\$BB\" mount --rbind /dev \"\$ROOTFS/dev\"
    # Zero-brick block isolation: hide all host /dev/block/* and expose ONLY the isolated loop-backed fake FRP file
    if [ -d \"\$ROOTFS/dev/block\" ]; then
        \"\$BB\" mount -t tmpfs -o size=2M,mode=0755 tmpfs \"\$ROOTFS/dev/block\" 2>/dev/null || true
        if [ -n \"\$FRP_LOOP\" ] && [ -b \"\$FRP_LOOP\" ]; then
            mkdir -p \"\$ROOTFS/dev/block/by-name\"
            touch \"\$ROOTFS/dev/block/by-name/frp\"
            \"\$BB\" mount --bind \"\$FRP_LOOP\" \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chown 1000:1000 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chmod 0660 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
            chcon u:object_r:frp_block_device:s0 \"\$ROOTFS/dev/block/by-name/frp\" 2>/dev/null || true
        fi
    fi
    \"\$BB\" mount --bind \"\$BDIR\" \"\$ROOTFS/dev/binderfs\"
    \"\$BB\" mount -t tmpfs -o mode=0755 tmpfs \"\$ROOTFS/dev/socket\"
    # Bridge read-only logging + host DNS/fwmark sockets so guest apps get real Wi-Fi DNS without mutating host netd
    for lsock in logdw logdr dnsproxyd fwmarkd; do
        if [ -S \"/dev/socket/\$lsock\" ]; then
            touch \"\$ROOTFS/dev/socket/\$lsock\"
            \"\$BB\" mount --bind \"/dev/socket/\$lsock\" \"\$ROOTFS/dev/socket/\$lsock\"
        fi
    done

    # Bind isolated guest /data (never host /data!)
    \"\$BB\" mount --bind \"\$GDATA\" \"\$ROOTFS/data\"
    if [ -n \"\$IPC_DIR\" ] && [ -d \"\$IPC_DIR\" ]; then
        mkdir -p \"\$ROOTFS/data/oneos_ipc\"
        \"\$BB\" mount --bind \"\$IPC_DIR\" \"\$ROOTFS/data/oneos_ipc\"
    fi

    # Scrub system-server-only initializer classes from preloaded-classes (read-only image untouched!)
    if [ -f \"\$ROOTFS/system/etc/preloaded-classes\" ]; then
        \"\$BB\" grep -vE \
            '^android\.app\.SystemServiceRegistry|^android\.telecom\.TelecomFrameworkInitializer|^android\.telephony\.TelephonyFrameworkInitializer|^android\.telephony\.TelephonyServicesInitializer|^android\.npumanager\.NpuManagerFrameworkInitializer|^android\.content\.pm\.webapp\.WebAppFrameworkInitializer|^android\.nfc\.NfcFrameworkInitializer' \
            \"\$ROOTFS/system/etc/preloaded-classes\" > \"\$GDATA/preloaded-classes.clean\" 2>/dev/null || true
        chmod 0644 \"\$GDATA/preloaded-classes.clean\" 2>/dev/null || true
        \"\$BB\" mount --bind \"\$GDATA/preloaded-classes.clean\" \"\$ROOTFS/system/etc/preloaded-classes\"
    fi

    # Pivot into AOSP 16 rootfs and detach host root completely
    cd \"\$ROOTFS\"
    \"\$BB\" pivot_root . postinstall
    GBB=/data/oneos_bin/busybox
    \"\$GBB\" mount -t proc proc /proc
    \"\$GBB\" mount --bind /dev/null /proc/sysrq-trigger
    \"\$GBB\" umount -l /postinstall
    \"\$GBB\" mount -t tmpfs tmpfs /tmp 2>/dev/null || true

    # Prepare isolated guest /mnt, /data_mirror, /data/data, dalvik-cache, and /storage
    \"\$GBB\" mount -t tmpfs -o mode=0755 tmpfs /mnt 2>/dev/null || true
    mkdir -p /mnt/expand /mnt/asec /mnt/obb /mnt/runtime/default /mnt/runtime/read /mnt/runtime/write /mnt/runtime/full /mnt/user/0/emulated /mnt/installer/0/emulated /mnt/androidwritable/0/emulated /mnt/pass_through/0/emulated
    chmod 0755 /mnt/expand 2>/dev/null || true
    \"\$GBB\" mount --make-shared /mnt 2>/dev/null || true
    mkdir -p /data/data /data/user/0 /data/user_de/0 /data/dalvik-cache/arm64 /data/resource-cache /data/system /data/system_ce/0 /data/system_de/0 /data/misc/installd /data/misc/user/0 /data/misc/profiles/cur/0 /data/misc/profiles/ref /data/misc/prereboot /data/misc_ce/0 /data/misc_de/0 /data/vendor_ce/0 /data/vendor_de/0 /data/app /data/app-private /data/app-ephemeral /data/app-asec /data/app-lib /data/app-staging /data/incremental /data/rollback /data/rollback-observer /data/media/0 /data/fonts/files /data/misc/apexdata/com.android.art/dalvik-cache /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.bt /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata/com.android.permission
    \"\$GBB\" mount --bind /data/user/0 /data/data 2>/dev/null || true
    \"\$GBB\" mount -t tmpfs tmpfs /data_mirror 2>/dev/null || true
    mkdir -p /data_mirror/data_ce/null/0 /data_mirror/data_de/null/0 /data_mirror/misc_ce/null/0 /data_mirror/misc_de/null/0 /data_mirror/misc_ce/0 /data_mirror/misc_de/0 /data_mirror/cur_profiles /data_mirror/ref_profiles
    \"\$GBB\" mount --bind /data/user/0 /data_mirror/data_ce/null/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/user_de/0 /data_mirror/data_de/null/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc_ce/0 /data_mirror/misc_ce/null/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc_de/0 /data_mirror/misc_de/null/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc_ce/0 /data_mirror/misc_ce/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc_de/0 /data_mirror/misc_de/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc/profiles/cur /data_mirror/cur_profiles 2>/dev/null || true
    \"\$GBB\" mount --bind /data/misc/profiles/ref /data_mirror/ref_profiles 2>/dev/null || true
    \"\$GBB\" mount -t tmpfs tmpfs /storage 2>/dev/null || true
    mkdir -p /data/media/0/DCIM/Camera /data/media/0/Pictures /data/media/0/Download /data/media/0/Movies /data/media/0/Music /data/media/0/Documents
    chown -R 1023:1023 /data/media 2>/dev/null || true
    chmod -R 0775 /data/media 2>/dev/null || true
    mkdir -p /storage/emulated /mnt/user/0/emulated/0 /mnt/pass_through/0/emulated/0 /mnt/installer/0/emulated/0 /mnt/androidwritable/0/emulated/0
    \"\$GBB\" mount --bind /data/media /storage/emulated 2>/dev/null || true
    \"\$GBB\" mount --bind /data/media/0 /mnt/user/0/emulated/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/media/0 /mnt/pass_through/0/emulated/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/media/0 /mnt/installer/0/emulated/0 2>/dev/null || true
    \"\$GBB\" mount --bind /data/media/0 /mnt/androidwritable/0/emulated/0 2>/dev/null || true

    export PATH=/system/bin:/system/xbin
    export TMPDIR=/data/local/tmp

    echo '=== PIVOTED INSIDE AOSP 16 CONTAINER ==='
    grep -E '^ro\.build\.(display\.id|version\.release|version\.sdk)=' /system/build.prop | head -n 6
    echo \"ROOT_SYSRQ_MASKED=\$(cat /proc/self/mountinfo | grep -c sysrq-trigger || true)\"

    # Label isolated binderfs nodes BEFORE launching servicemanager / HALs under SELinux Enforcing
    chcon u:object_r:binder_device:s0 /dev/binderfs/binder 2>/dev/null || true
    chcon u:object_r:hwbinder_device:s0 /dev/binderfs/hwbinder 2>/dev/null || true
    chcon u:object_r:vndbinder_device:s0 /dev/binderfs/vndbinder 2>/dev/null || true

    # 1. Start AOSP 16's own servicemanager on isolated binderfs (in u:r:servicemanager:s0 so Watchdog getServiceDebugInfo passes SELinux!)
    /system/bin/runcon u:r:servicemanager:s0 /system/bin/servicemanager > /data/local/tmp/sm.log 2>&1 &
    SM_PID=\$!
    sleep 1
    if ! kill -0 \$SM_PID 2>/dev/null; then
        /system/bin/servicemanager > /data/local/tmp/sm.log 2>&1 &
        SM_PID=\$!
        sleep 1
    fi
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

    # 4. Safe isolated Graphics Allocator-V2 (DMA-BUF only, zero display touch) in native SELinux domain + Headless Composer3 + SurfaceFlinger
    ALLOC_PID=""
    ALLOC_BIN=""
    if [ -x /vendor/bin/hw/mt6789/android.hardware.graphics.allocator-V2-service-mediatek.mt6789 ]; then
        ALLOC_BIN=/vendor/bin/hw/mt6789/android.hardware.graphics.allocator-V2-service-mediatek.mt6789
    elif [ -x /vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek ]; then
        ALLOC_BIN=/vendor/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek
    fi
    if [ -n \"\$ALLOC_BIN\" ]; then
        /system/bin/runcon u:r:hal_graphics_allocator_default:s0 \"\$ALLOC_BIN\" </dev/null >/dev/null 2>&1 &
        ALLOC_PID=\$!
        sleep 0.5
        if ! kill -0 \$ALLOC_PID 2>/dev/null; then
            \"\$ALLOC_BIN\" > /data/local/tmp/alloc.log 2>&1 &
            ALLOC_PID=\$!
        fi
    fi
    HC3_PID=""
    if [ -x /data/oneos_bin/oneos-headless-composer3 ]; then
        echo '=== AOSP 16 HEADLESS COMPOSER3 + ALLOCATOR ==='
        /data/oneos_bin/oneos-headless-composer3 > /data/local/tmp/hc3.log 2>&1 &
        HC3_PID=\$!
        sleep 1
        kill -0 \$HC3_PID 2>/dev/null && echo \"AOSP16_HC3_ALIVE=1 pid=\$HC3_PID\" || echo 'AOSP16_HC3_ALIVE=0'
        if [ -n \"\$ALLOC_PID\" ] && kill -0 \$ALLOC_PID 2>/dev/null; then
            ALLOC_CTX=\$(cat \"/proc/\$ALLOC_PID/attr/current\" 2>/dev/null | tr -d '\0' || echo unknown)
            echo \"AOSP16_ALLOC_ALIVE=1 pid=\$ALLOC_PID ctx=\$ALLOC_CTX\"
        else
            echo 'AOSP16_ALLOC_ALIVE=0'
        fi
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

    # Label isolated guest /data and /dev/socket for SELinux Enforcing (host untouched!)
    chcon -R u:object_r:system_data_file:s0 /data 2>/dev/null || true
    # Keep /data/resource-cache as resourcecache_data_file so Gesture Nav & Material You idmaps load!
    chown -R 1000:1000 /data/resource-cache 2>/dev/null || true
    chmod 0771 /data/resource-cache 2>/dev/null || true
    chmod 0644 /data/resource-cache/* 2>/dev/null || true
    chcon -R u:object_r:resourcecache_data_file:s0 /data/resource-cache 2>/dev/null || true
    # Keep isolated /data/media world-writable + media_rw_data_file so Camera2 & apps write to /storage/emulated/0
    chmod -R 0777 /data/media 2>/dev/null || true
    chcon -R u:object_r:media_rw_data_file:s0 /data/media 2>/dev/null || true
    chcon u:object_r:socket_device:s0 /dev/socket 2>/dev/null || true
    chown 1000:1000 /data/system /data/system_ce /data/system_ce/0 /data/system_de /data/system_de/0 /data/misc /data/misc_ce /data/misc_ce/0 /data/misc_de /data/misc_de/0 /data/user /data/user/0 /data/user_de /data/user_de/0 /data/app /data/fonts /data/fonts/files /data/misc/apexdata /data/misc/apexdata/com.android.tethering /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.bt /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata /data/misc_ce/0/apexdata/com.android.permission 2>/dev/null || true
    chmod 0775 /data/system /data/system_ce /data/system_ce/0 /data/system_de /data/system_de/0 /data/misc /data/misc_ce /data/misc_ce/0 /data/misc_de /data/misc_de/0 /data/user /data/user/0 /data/user_de /data/user_de/0 /data/app /data/fonts /data/fonts/files /data/misc/apexdata /data/misc/apexdata/com.android.tethering /data/misc/apexdata/com.android.tethering/netstats /data/misc/apexdata/com.android.permission /data/misc/apexdata/com.android.wifi /data/misc/apexdata/com.android.bt /data/misc/apexdata/com.android.scheduling /data/misc/apexdata/com.android.statsd /data/misc_de/0/apexdata /data/misc_de/0/apexdata/com.android.permission /data/misc_ce/0/apexdata /data/misc_ce/0/apexdata/com.android.permission 2>/dev/null || true

    # Start sandboxed property_service sink + read-only apexservice stub (never touches host!)
    PROP_PID=""
    if [ -x /data/oneos_bin/oneos-prop-sink ]; then
        /data/oneos_bin/oneos-prop-sink > /data/local/tmp/prop_sink.log 2>&1 &
        PROP_PID=\$!
        sleep 0.2
    fi
    APEX_PID=""
    CAMPROV_PID=""
    CAMSRV_PID=""
    APEX_ARGS=""
    if [ -x /data/oneos_bin/oneos-camera-provider ] && [ -x /system/bin/cameraserver ]; then
        APEX_ARGS="--no-camera-stub"
    fi
    if [ -x /data/oneos_bin/oneos-apex-stub ]; then
        /data/oneos_bin/oneos-apex-stub \$APEX_ARGS > /data/local/tmp/apex_stub.log 2>&1 &
        APEX_PID=\$!
        sleep 0.2
    fi
    if [ -x /data/oneos_bin/oneos-camera-provider ] && [ -x /system/bin/cameraserver ]; then
        /data/oneos_bin/oneos-camera-provider --sock /data/oneos_ipc/camera.sock > /data/local/tmp/camera_provider.log 2>&1 &
        CAMPROV_PID=\$!
        sleep 0.3
        /system/bin/cameraserver > /data/local/tmp/cameraserver.log 2>&1 &
        CAMSRV_PID=\$!
        sleep 0.4
        kill -0 \$CAMPROV_PID 2>/dev/null && echo \"AOSP16_CAMPROV_ALIVE=1 pid=\$CAMPROV_PID\" || echo 'AOSP16_CAMPROV_ALIVE=0'
        kill -0 \$CAMSRV_PID 2>/dev/null && echo \"AOSP16_CAMSRV_ALIVE=1 pid=\$CAMSRV_PID\" || echo 'AOSP16_CAMSRV_ALIVE=0'
    fi
    HEALTH_PID=""
    if [ -x /vendor/bin/hw/android.hardware.health-service.example ]; then
        /vendor/bin/hw/android.hardware.health-service.example > /data/local/tmp/health.log 2>&1 &
        HEALTH_PID=\$!
        sleep 0.2
    fi
    INSTALLD_PID=""
    if [ -x /system/bin/installd ]; then
        /system/bin/installd > /data/local/tmp/installd.log 2>&1 &
        INSTALLD_PID=\$!
        sleep 0.3
    fi
    IDMAP_PID=""
    if [ -x /system/bin/idmap2d ]; then
        /system/bin/idmap2d > /data/local/tmp/idmap2d.log 2>&1 &
        IDMAP_PID=\$!
        sleep 0.2
    fi
    SWCODEC_PID=""
    if [ -x /apex/com.android.media.swcodec/bin/mediaswcodec ]; then
        /apex/com.android.media.swcodec/bin/mediaswcodec > /data/local/tmp/swcodec.log 2>&1 &
        SWCODEC_PID=\$!
        sleep 0.2
    fi

    # Clear stale PackageWatchdog/RescueParty counters inside isolated guest /data so RescueParty never fires WARM_REBOOT
    rm -f /data/system/package-watchdog.xml /data/system/rescue* 2>/dev/null || true

    # 5. Launch isolated AOSP 16 zygote + system_server (wait up to 110s for BOOT_COMPLETED + Launcher3)
    ZYG_PID=""
    if [ -x /data/oneos_bin/oneos-zygote-launcher ]; then
        echo '=== AOSP 16 ISOLATED ZYGOTE + SYSTEM_SERVER (max 110s) ==='
        /data/oneos_bin/oneos-zygote-launcher > /data/local/tmp/zygote.log 2>&1 &
        ZYG_PID=\$!
        t=0
        UI_SEEN=0
        while [ \$t -lt 110 ]; do
            sleep 3
            t=\$((t + 3))
            if ! kill -0 \$ZYG_PID 2>/dev/null; then
                echo \"[\${t}s] zygote64 exited early\"
                break
            fi
            SVC_CNT=\$(timeout 2 /system/bin/service list 2>/dev/null | wc -l || echo 0)
            SS_LINE=\$(ps -o pid,ppid,args -A 2>/dev/null | awk -v z=\"\$ZYG_PID\" '\$2==z {print \$1\":\"\$3}' | tr '\n' ' ')
            echo \"[\${t}s] services=\$SVC_CNT children=[\$SS_LINE]\"
            UNLOCKED=0
            if [ \"\$t\" -ge 54 ] && timeout 2 /system/bin/dumpsys user 2>/dev/null | grep -q 'RUNNING_UNLOCKED'; then
                UNLOCKED=1
            fi
            if [ \"\$UNLOCKED\" = \"1\" ] || echo \"\$SS_LINE\" | grep -qE 'launcher3'; then
                UI_SEEN=\$((UI_SEEN + 1))
                if [ \"\$UI_SEEN\" -ge 2 ] || [ \"\$UNLOCKED\" = \"1\" ]; then
                    echo \"[\${t}s] AOSP 16 User 0 UNLOCKED / Launcher3 ready — bringing QuickstepLauncher HOME to front...\"
                    timeout 3 /system/bin/settings put global device_provisioned 1 2>/dev/null || true
                    timeout 3 /system/bin/settings put secure user_setup_complete 1 2>/dev/null || true
                    timeout 3 /system/bin/settings put system screen_off_timeout 600000 2>/dev/null || true
                    timeout 3 /system/bin/svc power stayon true 2>/dev/null || true
                    timeout 3 /system/bin/locksettings set-disabled true 2>/dev/null || true
                    timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                    timeout 3 /system/bin/wm dismiss-keyguard 2>/dev/null || true
                    timeout 8 /system/bin/am start -W -a android.intent.action.MAIN -c android.intent.category.HOME 2>/dev/null || true
                    timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                    sleep 2
                    break
                fi
            elif echo \"\$SS_LINE\" | grep -qE 'systemui' && [ \"\$t\" -ge 90 ]; then
                echo \"[\${t}s] Fallback trigger: launching HOME...\"
                timeout 3 /system/bin/settings put global device_provisioned 1 2>/dev/null || true
                timeout 3 /system/bin/settings put secure user_setup_complete 1 2>/dev/null || true
                timeout 3 /system/bin/svc power stayon true 2>/dev/null || true
                timeout 3 /system/bin/locksettings set-disabled true 2>/dev/null || true
                timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                timeout 3 /system/bin/wm dismiss-keyguard 2>/dev/null || true
                timeout 8 /system/bin/am start -W -a android.intent.action.MAIN -c android.intent.category.HOME 2>/dev/null || true
                timeout 3 /system/bin/input keyevent 224 2>/dev/null || true
                sleep 2
                break
            fi
        done
        if [ -n \"\$IPC_DIR\" ] && [ -d /data/oneos_ipc ]; then
            if ! kill -0 \$ZYG_PID 2>/dev/null; then
                echo 'GUEST_BOOT_FAILED=zygote_exited_early'
                touch /data/oneos_ipc/guest.failed
            else
                echo '=== ERVINOS v2 ZERO-COPY 120Hz DMA-BUF & MULTI-TOUCH BRIDGE ACTIVE ==='
                # Keep Bluetooth enabled as a package (required by BluetoothManagerService) but OFF, and disable vendorless NFC
                timeout 3 /system/bin/settings put global bluetooth_on 0 >/dev/null 2>&1 || true
                timeout 3 /system/bin/settings put global ble_scan_always_enabled 0 >/dev/null 2>&1 || true
                timeout 3 /system/bin/settings put global captive_portal_mode 0 >/dev/null 2>&1 || true
                timeout 3 /system/bin/svc bluetooth disable >/dev/null 2>&1 || true
                timeout 3 /system/bin/pm disable-user --user 0 com.android.nfc >/dev/null 2>&1 || true
                # Mount isolated emulated;0 through StorageManagerService so PRIMARY|VISIBLE_FOR_WRITE flags are set!
                timeout 4 /system/bin/sm mount 'emulated;0' >/dev/null 2>&1 || true
                # Ensure Camera2 has storage + camera permissions & writable /storage/emulated/0/DCIM/Camera
                chmod -R 0777 /data/media /storage/emulated/0 2>/dev/null || true
                chcon -R u:object_r:media_rw_data_file:s0 /data/media 2>/dev/null || true
                for cperm in android.permission.CAMERA android.permission.RECORD_AUDIO android.permission.READ_MEDIA_IMAGES android.permission.READ_MEDIA_VIDEO android.permission.WRITE_EXTERNAL_STORAGE android.permission.READ_EXTERNAL_STORAGE; do
                    timeout 2 /system/bin/pm grant com.android.camera2 "\$cperm" >/dev/null 2>&1 || true
                done
                timeout 2 /system/bin/appops set com.android.camera2 LEGACY_STORAGE allow >/dev/null 2>&1 || true
                timeout 2 /system/bin/appops set com.android.camera2 MANAGE_EXTERNAL_STORAGE allow >/dev/null 2>&1 || true

                # Launch isolated guest Wi-Fi NetworkAgent so apps see validated online Wi-Fi
                NETAG_PID=""
                if [ -f /data/oneos_bin/oneos-net-agent.dex ]; then
                    CLASSPATH=/data/oneos_bin/oneos-net-agent.dex /system/bin/app_process64 /system/bin OneosNetAgent > /data/local/tmp/net_agent.log 2>&1 &
                    NETAG_PID=\$!
                    sleep 0.5
                fi

                # Launch native 120 Hz 10-finger Binder multi-touch injector (stays alive across Standby/Resume)
                INJ_PID=""
                if [ -x /data/oneos_bin/oneos-input-injector ]; then
                    /data/oneos_bin/oneos-input-injector --sock /data/oneos_ipc/touch.sock > /data/local/tmp/input_injector.log 2>&1 &
                    INJ_PID=\$!
                    sleep 0.3
                fi

                # Trigger one fresh frame so composer3 caches clientTarget DMA-BUF slots, then signal READY
                timeout 2 /system/bin/input keyevent 224 >/dev/null 2>&1 || true
                touch /data/oneos_ipc/guest.ready

                # Zero-CPU idle wait loop (0% CPU! DMA-BUF frames flow directly via oneos-headless-composer3 -> frame.sock!)
                while [ ! -f /data/oneos_ipc/guest.stop ] && kill -0 \$ZYG_PID 2>/dev/null; do
                    if [ -f /data/oneos_ipc/guest.nudge ]; then
                        rm -f /data/oneos_ipc/guest.nudge 2>/dev/null || true
                        timeout 2 /system/bin/input keyevent 224 >/dev/null 2>&1 || true
                    fi
                    sleep 0.5
                done
                [ -n \"\$INJ_PID\" ] && kill -TERM \"\$INJ_PID\" 2>/dev/null || true
                [ -n \"\$NETAG_PID\" ] && kill -TERM \"\$NETAG_PID\" 2>/dev/null || true
                echo '=== ERVINOS v2 LIVE BRIDGE STOPPED CLEANLY ==='
            fi
        fi

        echo '=== AOSP 16 SF DUMP + VIRTUAL SCREENCAP PROBE ==='
        timeout 4 /system/bin/dumpsys SurfaceFlinger > /data/local/tmp/sf_dump.txt 2>/dev/null || true
        if timeout 15 /system/bin/screencap -p /data/local/tmp/aosp16_virtual.png 2>/data/local/tmp/screencap.err; then
            ls -lh /data/local/tmp/aosp16_virtual.png
        else
            cat /data/local/tmp/screencap.err 2>/dev/null | head -n 5 || true
        fi
        if timeout 15 /system/bin/screencap /data/local/tmp/aosp16_raw.bin 2>/dev/null; then
            RAW_BYTES=\$(wc -c < /data/local/tmp/aosp16_raw.bin 2>/dev/null || echo 0)
            echo \"VIRTUAL_RAW_BYTES=\$RAW_BYTES\"
            rm -f /data/local/tmp/aosp16_raw.bin
        fi
        PNG_BYTES=\$(wc -c < /data/local/tmp/aosp16_virtual.png 2>/dev/null || echo 0)
        echo \"VIRTUAL_PNG_BYTES=\$PNG_BYTES\"
        echo '=== AOSP 16 USER & TOP ACTIVITY ==='
        timeout 3 /system/bin/dumpsys user 2>/dev/null | grep -E 'UserInfo|State:|mUnlocked' | head -n 10 || true
        timeout 3 /system/bin/dumpsys activity activities 2>/dev/null | grep -E 'ResumedActivity|mFocusedApp|FallbackHome|Launcher' | head -n 12 || true
        echo '=== AOSP 16 USER UNLOCK LOGCAT ==='
        timeout 4 /system/bin/logcat -d -t 500 2>/dev/null | grep -iE 'UserController|FallbackHome|Launcher3|OnBootPhase_1000' | tail -n 20 || true
        echo '=== AOSP 16 LIVE WINDOWS ==='
        timeout 3 /system/bin/dumpsys window windows 2>/dev/null | grep -E 'Window #|mCurrentFocus|mFocusedApp' | head -n 15 || true
        kill -0 \$ZYG_PID 2>/dev/null && echo \"AOSP16_ZYGOTE_ALIVE=1 pid=\$ZYG_PID\" || echo 'AOSP16_ZYGOTE_ALIVE=0'
        echo '=== ISOLATED ZYGOTE LOGCAT (tail 25) ==='
        timeout 4 /system/bin/logcat -d -t 300 --pid=\$ZYG_PID 2>&1 | tail -n 25 || true
        SS_PID=\$(ps -o pid,ppid -A 2>/dev/null | awk -v z=\"\$ZYG_PID\" '\$2==z {print \$1; exit}')
        if [ -n \"\$SS_PID\" ]; then
            echo \"=== ISOLATED CHILD (pid=\$SS_PID) LOGCAT (tail 30) ===\"
            timeout 4 /system/bin/logcat -d -t 300 --pid=\$SS_PID 2>&1 | tail -n 30 || true
        fi
    fi

    echo '=== ISOLATED SERVICE LIST (top 50) ==='
    timeout 3 /system/bin/service list 2>&1 | head -n 50 || true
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
    [ -n \"\$INSTALLD_PID\" ] && kill -TERM \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && kill -TERM \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && kill -TERM \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && kill -TERM \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && kill -TERM \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && kill -TERM \$PROP_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && kill -TERM \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && kill -TERM \$HEALTH_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -TERM \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -TERM \$ALLOC_PID 2>/dev/null || true
    sleep 0.3
    kill -KILL \$SF_PID 2>/dev/null || true
    [ -n \"\$INSTALLD_PID\" ] && kill -KILL \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && kill -KILL \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && kill -KILL \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && kill -KILL \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && kill -KILL \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && kill -KILL \$PROP_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && kill -KILL \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && kill -KILL \$HEALTH_PID 2>/dev/null || true
    [ -n \"\$HC3_PID\" ] && kill -KILL \$HC3_PID 2>/dev/null || true
    [ -n \"\$ALLOC_PID\" ] && kill -KILL \$ALLOC_PID 2>/dev/null || true
    wait \$SF_PID 2>/dev/null || true
    [ -n \"\$INSTALLD_PID\" ] && wait \$INSTALLD_PID 2>/dev/null || true
    [ -n \"\$IDMAP_PID\" ] && wait \$IDMAP_PID 2>/dev/null || true
    [ -n \"\$SWCODEC_PID\" ] && wait \$SWCODEC_PID 2>/dev/null || true
    [ -n \"\$CAMSRV_PID\" ] && wait \$CAMSRV_PID 2>/dev/null || true
    [ -n \"\$CAMPROV_PID\" ] && wait \$CAMPROV_PID 2>/dev/null || true
    [ -n \"\$PROP_PID\" ] && wait \$PROP_PID 2>/dev/null || true
    [ -n \"\$APEX_PID\" ] && wait \$APEX_PID 2>/dev/null || true
    [ -n \"\$HEALTH_PID\" ] && wait \$HEALTH_PID 2>/dev/null || true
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
if [ -n "$FRP_LOOP" ]; then
    "$BB" losetup -d "$FRP_LOOP" 2>/dev/null || true
fi
/data/adb/ksu/bin/resetprop -n --delete sys.cppreopt 2>/dev/null || true
