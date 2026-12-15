#!/system/bin/sh
# Phase 2 Zero-Stop Fullscreen AOSP 16 Launcher (charoite / HyperOS 3)
#
# Safety guarantees (LOCKED BOOTLOADER + TEMP ROOT):
#   - NEVER stops host SurfaceFlinger, zygote, system_server, netd, or wificond.
#   - Wireless ADB & Wi-Fi stay 100% online throughout the entire session.
#   - Host HyperOS 3 stays completely untouched while guest AOSP 16 boots in background.
#   - Dual safety watchdog is ALWAYS armed BEFORE fullscreen presentation & touch grab begin:
#       1) Vol+ & Vol- held 3 seconds (event0 + event1) -> immediate return to HyperOS 3
#       2) Automatic return timer (default 60s) -> immediate return unless confirmed
#          via `/data/adb/oneos-mi/run/watchdog.confirm` (`oneos-mi confirm`).
#   - Supports ONEOS_DRY_RUN=1 to verify all components without showing any overlay or grabbing touch.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp16-bp2a}"
TIMEOUT="${ONEOS_TIMEOUT:-60}"
HOLD_MS="${ONEOS_HOLD_MS:-3000}"
BOOT_WAIT="${ONEOS_BOOT_WAIT:-125}"
DRY_RUN="${ONEOS_DRY_RUN:-0}"
RUN_DIR="$BASE/run"
IPC_DIR="$RUN_DIR/ipc"
LOG="$BASE/logs/fullscreen-${GUEST}.log"

/system/bin/sh "$BASE/bin/preflight.sh"
mkdir -p "$RUN_DIR" "$IPC_DIR" "$BASE/logs"

for bin in oneos-watchdog oneos-touch-router oneos-display-presenter; do
    if [ ! -x "$BASE/bin/$bin" ]; then
        echo "MISSING_PHASE2_BIN=$BASE/bin/$bin" >&2
        exit 1
    fi
done

if [ "$DRY_RUN" = "1" ]; then
    echo "=== PHASE 2 DRY-RUN VERIFICATION (ZERO HOST IMPACT) ==="
    "$BASE/bin/oneos-watchdog" --dry-run --timeout 2 --hold-ms "$HOLD_MS" || true
    "$BASE/bin/oneos-touch-router" --dry-run
    "$BASE/bin/oneos-display-presenter" --dry-run
    echo "PHASE2_DRY_RUN=PASS"
    exit 0
fi

WD_PID=""
TR_PID=""
PR_PID=""
GUEST_PID=""

cleanup_phase2() {
    # 1. Release physical touch and fullscreen overlay FIRST (< 16 ms return to HyperOS 3)
    [ -n "$TR_PID" ] && kill -TERM "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -TERM "$PR_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -TERM "$WD_PID" 2>/dev/null || true
    touch "$IPC_DIR/guest.stop" 2>/dev/null || true
    sleep 0.3
    [ -n "$TR_PID" ] && kill -KILL "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -KILL "$PR_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -KILL "$WD_PID" 2>/dev/null || true

    # 2. Allow guest container to exit cleanly, then force-stop if needed
    if [ -n "$GUEST_PID" ] && kill -0 "$GUEST_PID" 2>/dev/null; then
        sleep 2
        kill -TERM "$GUEST_PID" 2>/dev/null || true
        sleep 1
        kill -KILL "$GUEST_PID" 2>/dev/null || true
    fi
    rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/guest.pid"
    "$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
    /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
    echo "[$(date '+%F %T')] Phase 2 fullscreen session cleaned up; HyperOS 3 active" | tee -a "$LOG"
}
trap cleanup_phase2 EXIT INT TERM

# Clean any leftover IPC mount, then mount 32 MiB RAM tmpfs (zero UFS wear!)
"$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
"$BB" mount -t tmpfs -o size=32M,mode=0777 tmpfs "$IPC_DIR"
rm -f "$RUN_DIR/watchdog.confirm" "$IPC_DIR/guest.ready" "$IPC_DIR/guest.stop" "$IPC_DIR/guest_frame.raw" "$IPC_DIR/touch.fifo"
mkfifo "$IPC_DIR/touch.fifo"
chmod 0666 "$IPC_DIR/touch.fifo"

echo "[$(date '+%F %T')] Phase 2: Booting isolated $GUEST in background (HyperOS 3 stays untouched)..." | tee "$LOG"
ONEOS_GUEST="$GUEST" ONEOS_IPC_DIR="$IPC_DIR" /system/bin/sh "$BASE/bin/guest_start_virtual.sh" >> "$LOG" 2>&1 &
GUEST_PID=$!
echo "$GUEST_PID" > "$RUN_DIR/guest.pid"

# Wait for guest AOSP 16 to reach Launcher3 + write its first live frame
waited=0
while [ "$waited" -lt "$BOOT_WAIT" ]; do
    if [ -f "$IPC_DIR/guest.ready" ] && [ -f "$IPC_DIR/guest_frame.raw" ]; then
        echo "[$(date '+%F %T')] Guest $GUEST READY after ${waited}s — activating Zero-Stop Fullscreen!" | tee -a "$LOG"
        break
    fi
    if ! kill -0 "$GUEST_PID" 2>/dev/null; then
        echo "[$(date '+%F %T')] ERROR: Guest container exited before becoming ready (${waited}s)" | tee -a "$LOG"
        exit 2
    fi
    sleep 1
    waited=$((waited + 1))
done

if [ ! -f "$IPC_DIR/guest.ready" ]; then
    echo "[$(date '+%F %T')] ERROR: Guest $GUEST did not signal ready within ${BOOT_WAIT}s" | tee -a "$LOG"
    exit 3
fi

# Arm dual safety watchdog BEFORE taking over display or touch
echo "[$(date '+%F %T')] Arming dual watchdog (timeout=${TIMEOUT}s, Vol+&Vol-=${HOLD_MS}ms)" | tee -a "$LOG"
"$BASE/bin/oneos-watchdog" --timeout "$TIMEOUT" --hold-ms "$HOLD_MS" \
    --confirm-file "$RUN_DIR/watchdog.confirm" --target-pid "$$" \
    --on-trigger "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 &
WD_PID=$!

# Start Zero-Stop fullscreen presenter reading live atomic frames from RAM tmpfs
"$BASE/bin/oneos-display-presenter" --width 1080 --height 2392 \
    --frame-file "$IPC_DIR/guest_frame.raw" >> "$LOG" 2>&1 &
PR_PID=$!

# Start exclusive Goodix touch grab + router -> guest touch.fifo
"$BASE/bin/oneos-touch-router" --width 1080 --height 2392 \
    --out "$IPC_DIR/touch.fifo" >> "$LOG" 2>&1 &
TR_PID=$!

echo "PHASE2_FULLSCREEN_ACTIVE=1 guest=$GUEST timeout=${TIMEOUT}s hold_ms=${HOLD_MS}ms" | tee -a "$LOG"

# Wait until watchdog triggers (Vol+&Vol- 3s or countdown) or guest stops
wait "$WD_PID" 2>/dev/null || true
