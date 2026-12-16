#!/system/bin/sh
# Safely stops any guest processes, unmounts all mounts under /data/adb/oneos-mi,
# and detaches all loop devices recorded in /data/adb/oneos-mi/run/guest.loops.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"

# 0. Immediately release physical screen, touch, camera, and audio FIRST (< 16 ms return to HyperOS 3)
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
touch "$BASE/run/ipc/guest.stop" 2>/dev/null || true

# 1. Stop tracked guest PIDs if any
if [ -f "$BASE/run/guest.pid" ]; then
    GPID=$(cat "$BASE/run/guest.pid" 2>/dev/null || true)
    if [ -n "$GPID" ] && kill -0 "$GPID" 2>/dev/null; then
        kill -TERM -"$GPID" 2>/dev/null || kill -TERM "$GPID" 2>/dev/null || true
        sleep 1
        kill -KILL -"$GPID" 2>/dev/null || kill -KILL "$GPID" 2>/dev/null || true
    fi
    rm -f "$BASE/run/guest.pid"
fi
sleep 0.2
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
# NEVER scan /proc/*/mountinfo to kill PIDs! Android host daemons (vold/zygote/system_server)
# run in private mount namespaces with shared propagation and inherit host mountinfo entries.
# Only terminate processes explicitly launched from /data/oneos_bin/ or tracked in guest.pid/cgroup.
pkill -KILL -f '/data/oneos_bin/' 2>/dev/null || true
if [ -f "$BASE/run/guest.cgroup" ]; then
    CGDIR=$(cat "$BASE/run/guest.cgroup" 2>/dev/null || true)
    if [ "$CGDIR" = "/sys/fs/cgroup/oneos_guest" ] && [ -d "$CGDIR" ]; then
        if [ -f "$CGDIR/cgroup.kill" ]; then
            echo 1 > "$CGDIR/cgroup.kill" 2>/dev/null || true
        elif [ -f "$CGDIR/cgroup.procs" ]; then
            while read -r cp; do
                [ -n "$cp" ] && kill -KILL "$cp" 2>/dev/null || true
            done < "$CGDIR/cgroup.procs"
        fi
        sleep 0.2
        "$BB" find "$CGDIR" -depth -type d 2>/dev/null | while read -r d; do
            rmdir "$d" 2>/dev/null || true
        done
    fi
    rm -f "$BASE/run/guest.cgroup"
fi
sleep 0.2
rm -f "$BASE/run/watchdog.confirm" 2>/dev/null || true

# 2. Unmount deepest-first every mount point strictly under /data/adb/oneos-mi
MOUNTS=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | "$BB" sort -r)
for m in $MOUNTS; do
    "$BB" umount "$m" 2>/dev/null || "$BB" umount -l "$m" 2>/dev/null || true
done

# 3. Detach tracked AND any leaked loop devices strictly backed by /data/adb/oneos-mi/
for lf in "$BASE/run/guest.loop" "$BASE/run/guest.loops"; do
    if [ -f "$lf" ]; then
        while read -r loopdev; do
            [ -n "$loopdev" ] && "$BB" losetup -d "$loopdev" 2>/dev/null || true
        done < "$lf"
        rm -f "$lf"
    fi
done
for loopdev in $("$BB" losetup -a 2>/dev/null | grep '/data/adb/oneos-mi/' | cut -d: -f1 || true); do
    [ -n "$loopdev" ] && "$BB" losetup -d "$loopdev" 2>/dev/null || true
done

LEFT=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | wc -l)
echo "GUEST STOP COMPLETE: remaining_mounts=$LEFT"
