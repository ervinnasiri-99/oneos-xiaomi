#!/system/bin/sh
# Safely stops any guest processes, unmounts all mounts under /data/adb/oneos-mi,
# and detaches all loop devices recorded in /data/adb/oneos-mi/run/guest.loops.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"

# 0. Immediately release physical screen & touch FIRST (< 16 ms return to HyperOS 3)
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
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
# Clean any orphaned guest container helpers (strictly inside guest root/cgroup, never host PIDs!)
pkill -KILL -f '/data/oneos_bin/' 2>/dev/null || true
HOST_SF_PID=$(awk '$1=="Name:" && $2=="surfaceflinger"{p=1} $1=="Pid:" && p{print $2; exit}' /proc/[0-9]*/status 2>/dev/null || true)
for p in $(pidof surfaceflinger 2>/dev/null || true); do
    ROOT_LINK=$(readlink "/proc/$p/root" 2>/dev/null || true)
    if [ "$p" != "$HOST_SF_PID" ] && [ "$ROOT_LINK" != "/" ] && [ -n "$ROOT_LINK" ]; then
        kill -KILL "$p" 2>/dev/null || true
    fi
done
rm -f "$BASE/run/watchdog.confirm" 2>/dev/null || true

# 2. Unmount deepest-first every mount point strictly under /data/adb/oneos-mi
MOUNTS=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | "$BB" sort -r)
for m in $MOUNTS; do
    "$BB" umount "$m" 2>/dev/null || "$BB" umount -l "$m" 2>/dev/null || true
done

# 3. Detach tracked loop devices (both legacy guest.loop and guest.loops)
for lf in "$BASE/run/guest.loop" "$BASE/run/guest.loops"; do
    if [ -f "$lf" ]; then
        while read -r loopdev; do
            [ -n "$loopdev" ] && "$BB" losetup -d "$loopdev" 2>/dev/null || true
        done < "$lf"
        rm -f "$lf"
    fi
done

LEFT=$(awk -v p="$BASE" '$5 == p || index($5, p "/") == 1 {print $5}' /proc/self/mountinfo | wc -l)
echo "GUEST STOP COMPLETE: remaining_mounts=$LEFT"
