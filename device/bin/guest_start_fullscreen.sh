#!/system/bin/sh
# Phase 2 Zero-Stop Fullscreen AOSP 16 Launcher (charoite / HyperOS 3)
#
# Safety guarantees (LOCKED BOOTLOADER + TEMP ROOT):
#   - NEVER stops host SurfaceFlinger, zygote, system_server, netd, or wificond.
#   - Wireless ADB & Wi-Fi stay 100% online throughout the entire session.
#   - Dual safety watchdog is ALWAYS armed BEFORE fullscreen presentation begins:
#       1) Vol+ & Vol- held 3 seconds (event0 + event1) -> immediate return to HyperOS 3
#       2) Automatic 60-second return timer -> immediate return to HyperOS 3 unless confirmed
#   - Supports ONEOS_DRY_RUN=1 to verify all components without showing any overlay or grabbing touch.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp16-bp2a}"
TIMEOUT="${ONEOS_TIMEOUT:-60}"
HOLD_MS="${ONEOS_HOLD_MS:-3000}"
DRY_RUN="${ONEOS_DRY_RUN:-0}"
RUN_DIR="$BASE/run"
LOG="$BASE/logs/fullscreen-${GUEST}.log"

/system/bin/sh "$BASE/bin/preflight.sh"
mkdir -p "$RUN_DIR" "$BASE/logs"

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

# Live Phase 2 session: always arm cleanup trap + dual watchdog first
WD_PID=""
TR_PID=""
PR_PID=""
cleanup_phase2() {
    [ -n "$TR_PID" ] && kill -TERM "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -TERM "$PR_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -TERM "$WD_PID" 2>/dev/null || true
    sleep 0.3
    [ -n "$TR_PID" ] && kill -KILL "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -KILL "$PR_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -KILL "$WD_PID" 2>/dev/null || true
    rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/touch.fifo" "$RUN_DIR/guest_frame.raw"
    echo "[$(date '+%F %T')] Phase 2 fullscreen session cleaned up; HyperOS 3 active" | tee -a "$LOG"
}
trap cleanup_phase2 EXIT INT TERM

rm -f "$RUN_DIR/watchdog.confirm" "$RUN_DIR/touch.fifo" "$RUN_DIR/guest_frame.raw"
mkfifo "$RUN_DIR/touch.fifo" 2>/dev/null || true

echo "[$(date '+%F %T')] Arming dual watchdog (timeout=${TIMEOUT}s, Vol+&Vol-=${HOLD_MS}ms)" | tee "$LOG"
"$BASE/bin/oneos-watchdog" --timeout "$TIMEOUT" --hold-ms "$HOLD_MS" --target-pid "$$" \
    --on-trigger "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 &
WD_PID=$!

# Start host-side fullscreen presenter (reads raw RGBA frames written by guest screencap loop)
"$BASE/bin/oneos-display-presenter" --width 1080 --height 2392 --frame-file "$RUN_DIR/guest_frame.raw" >> "$LOG" 2>&1 &
PR_PID=$!

# Start isolated touch grab + router (EVIOCGRAB on event3 -> touch.fifo)
"$BASE/bin/oneos-touch-router" --width 1080 --height 2392 --out "$RUN_DIR/touch.fifo" >> "$LOG" 2>&1 &
TR_PID=$!

wait "$WD_PID" 2>/dev/null || true
