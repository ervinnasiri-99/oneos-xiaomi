#!/system/bin/sh
# ErvinOS Phase 2 v2 — Zero-Stop 120 Hz DMA-BUF Fullscreen + Multi-Touch + <1s Standby Launcher
#
# Safety guarantees (LOCKED BOOTLOADER + TEMP ROOT):
#   - NEVER stops host SurfaceFlinger, zygote, system_server, netd, or wificond.
#   - Wireless ADB & Wi-Fi stay 100% online throughout the entire session.
#   - Host HyperOS 3 stays completely untouched while guest OS boots in background.
#   - Dual safety watchdog is ALWAYS armed BEFORE fullscreen presentation & touch grab begin:
#       1) Vol+ & Vol- held 3 seconds (event0 + event1) -> immediate <16ms return to HyperOS 3
#       2) Automatic return timer (default 60s) -> returns unless confirmed (`oneos-mi confirm`)
#   - ONEOS_STANDBY=1 (default): returning to HyperOS 3 keeps guest warm in RAM for <1s instant resume.
#     Use `oneos-mi stop` (or ONEOS_STANDBY=0) for Full Stop (frees 100% RAM & mounts).

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
GUEST="${ONEOS_GUEST:-aosp16-bp2a}"
TIMEOUT="${ONEOS_TIMEOUT:-60}"
HOLD_MS="${ONEOS_HOLD_MS:-3000}"
REFRESH_HZ="${ONEOS_REFRESH_HZ:-120}"
STANDBY="${ONEOS_STANDBY:-1}"
BOOT_WAIT="${ONEOS_BOOT_WAIT:-220}"
DRY_RUN="${ONEOS_DRY_RUN:-0}"
RUN_DIR="$BASE/run"
IPC_DIR="$RUN_DIR/ipc"
LOG="$BASE/logs/fullscreen-${GUEST}.log"

/system/bin/sh "$BASE/bin/preflight.sh"
mkdir -p "$RUN_DIR" "$IPC_DIR" "$BASE/logs"

for bin in oneos-watchdog oneos-touch-router oneos-display-presenter oneos-input-injector; do
    if [ ! -x "$BASE/bin/$bin" ]; then
        echo "MISSING_PHASE2_BIN=$BASE/bin/$bin" >&2
        exit 1
    fi
done

if [ "$DRY_RUN" = "1" ]; then
    echo "=== ERVINOS v2 DRY-RUN VERIFICATION (ZERO HOST IMPACT) ==="
    "$BASE/bin/oneos-watchdog" --dry-run --timeout 2 --hold-ms "$HOLD_MS" || true
    "$BASE/bin/oneos-touch-router" --dry-run
    "$BASE/bin/oneos-display-presenter" --dry-run
    echo "PHASE2_DRY_RUN=PASS"
    exit 0
fi

WD_PID=""
TR_PID=""
PR_PID=""
CAM_PID=""
AUD_PID=""
GUEST_PID=""

cleanup_phase2() {
    # 1. Release physical touch, fullscreen overlay, camera, and audio FIRST (< 16 ms return to HyperOS 3)
    [ -n "$TR_PID" ] && kill -TERM "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -TERM "$PR_PID" 2>/dev/null || true
    [ -n "$CAM_PID" ] && kill -TERM "$CAM_PID" 2>/dev/null || true
    [ -n "$AUD_PID" ] && kill -TERM "$AUD_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -TERM "$WD_PID" 2>/dev/null || true
    sleep 0.25
    [ -n "$TR_PID" ] && kill -KILL "$TR_PID" 2>/dev/null || true
    [ -n "$PR_PID" ] && kill -KILL "$PR_PID" 2>/dev/null || true
    [ -n "$CAM_PID" ] && kill -KILL "$CAM_PID" 2>/dev/null || true
    [ -n "$AUD_PID" ] && kill -KILL "$AUD_PID" 2>/dev/null || true
    [ -n "$WD_PID" ] && kill -KILL "$WD_PID" 2>/dev/null || true
    rm -f "$RUN_DIR/watchdog.confirm" "$IPC_DIR/frame.sock" "$IPC_DIR/camera.sock" "$IPC_DIR/audio.sock"

    if [ "$STANDBY" = "1" ]; then
        echo "[$(date '+%F %T')] ErvinOS Standby: HyperOS 3 active; $GUEST warm in RAM (<1s resume)" | tee -a "$LOG"
        return 0
    fi

    # Full Stop mode (ONEOS_STANDBY=0)
    touch "$IPC_DIR/guest.stop" 2>/dev/null || true
    if [ -n "$GUEST_PID" ] && kill -0 "$GUEST_PID" 2>/dev/null; then
        sleep 2
        kill -TERM "$GUEST_PID" 2>/dev/null || true
        sleep 1
        kill -KILL "$GUEST_PID" 2>/dev/null || true
    fi
    rm -f "$RUN_DIR/guest.pid" "$RUN_DIR/guest.name"
    "$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
    /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
    echo "[$(date '+%F %T')] ErvinOS Full Stop complete; HyperOS 3 active" | tee -a "$LOG"
}
trap cleanup_phase2 EXIT INT TERM

# Check if THE SAME guest is ALREADY warm in Standby (< 1s instant resume!)
# If a DIFFERENT guest is warm in Standby, stop it cleanly first before booting the newly selected guest!
WARM_RESUME=0
if [ -f "$RUN_DIR/guest.pid" ] && [ -f "$IPC_DIR/guest.ready" ]; then
    OLD_PID=$(cat "$RUN_DIR/guest.pid" 2>/dev/null || true)
    OLD_GUEST=$(cat "$RUN_DIR/guest.name" 2>/dev/null || true)
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        if [ "$OLD_GUEST" = "$GUEST" ]; then
            GUEST_PID="$OLD_PID"
            WARM_RESUME=1
            echo "[$(date '+%F %T')] ERVINOS_INSTANT_RESUME=1 guest=$GUEST pid=$GUEST_PID (<1s switch!)" | tee -a "$LOG"
        else
            echo "[$(date '+%F %T')] Switching warm Standby guest ($OLD_GUEST -> $GUEST): stopping old container cleanly..." | tee "$LOG"
            /system/bin/sh "$BASE/bin/guest_stop.sh" >> "$LOG" 2>&1 || true
        fi
    fi
fi

if [ "$WARM_RESUME" = "0" ]; then
    "$BB" umount "$IPC_DIR" 2>/dev/null || "$BB" umount -l "$IPC_DIR" 2>/dev/null || true
    "$BB" mount -t tmpfs -o size=32M,mode=0777 tmpfs "$IPC_DIR"
    rm -f "$RUN_DIR/watchdog.confirm" "$IPC_DIR/guest.ready" "$IPC_DIR/guest.failed" "$IPC_DIR/guest.stop" "$IPC_DIR/frame.sock" "$IPC_DIR/touch.sock"

    echo "[$(date '+%F %T')] ErvinOS v2: Booting isolated $GUEST @ ${REFRESH_HZ}Hz (HyperOS 3 stays untouched)..." | tee "$LOG"
    echo "$GUEST" > "$RUN_DIR/guest.name"
    ONEOS_GUEST="$GUEST" ONEOS_IPC_DIR="$IPC_DIR" ONEOS_REFRESH_HZ="$REFRESH_HZ" \
        "$BB" setsid /system/bin/sh "$BASE/bin/guest_start_virtual.sh" </dev/null >> "$LOG" 2>&1 &
    GUEST_PID=$!
    echo "$GUEST_PID" > "$RUN_DIR/guest.pid"

    waited=0
    while [ "$waited" -lt "$BOOT_WAIT" ]; do
        if [ -f "$IPC_DIR/guest.failed" ]; then
            echo "[$(date '+%F %T')] ERROR: Guest container reported boot failure (${waited}s)" | tee -a "$LOG"
            STANDBY=0
            exit 2
        fi
        if [ -f "$IPC_DIR/guest.ready" ]; then
            echo "[$(date '+%F %T')] Guest $GUEST READY after ${waited}s — activating 120Hz Zero-Copy Fullscreen!" | tee -a "$LOG"
            break
        fi
        if ! kill -0 "$GUEST_PID" 2>/dev/null; then
            echo "[$(date '+%F %T')] ERROR: Guest container exited before becoming ready (${waited}s)" | tee -a "$LOG"
            STANDBY=0
            exit 2
        fi
        sleep 1
        waited=$((waited + 1))
    done

    if [ ! -f "$IPC_DIR/guest.ready" ]; then
        echo "[$(date '+%F %T')] ERROR: Guest $GUEST did not signal ready within ${BOOT_WAIT}s" | tee -a "$LOG"
        STANDBY=0
        exit 3
    fi
fi

# Arm dual safety watchdog BEFORE taking over display or touch
TRIGGER_SCRIPT="$BASE/bin/guest_stop.sh"
[ "$STANDBY" = "1" ] && TRIGGER_SCRIPT="$BASE/bin/standby_detach.sh"

echo "[$(date '+%F %T')] Arming dual watchdog (timeout=${TIMEOUT}s, Vol+&Vol-=${HOLD_MS}ms, standby=${STANDBY})" | tee -a "$LOG"
"$BASE/bin/oneos-watchdog" --timeout "$TIMEOUT" --hold-ms "$HOLD_MS" \
    --confirm-file "$RUN_DIR/watchdog.confirm" \
    --on-trigger "$TRIGGER_SCRIPT" >> "$LOG" 2>&1 &
WD_PID=$!

# Start v2 Zero-Copy DMA-BUF presenter listening on frame.sock
"$BASE/bin/oneos-display-presenter" --width 1080 --height 2392 --refresh-hz "$REFRESH_HZ" \
    --frame-sock "$IPC_DIR/frame.sock" >> "$LOG" 2>&1 &
PR_PID=$!
sleep 0.2
# Nudge guest SurfaceFlinger so composer3 connects & presents immediately
touch "$IPC_DIR/guest.nudge" 2>/dev/null || true

# Start v2 120 Hz 10-finger Goodix touch router -> guest oneos-input-injector touch.sock
"$BASE/bin/oneos-touch-router" --width 1080 --height 2392 \
    --out-sock "$IPC_DIR/touch.sock" >> "$LOG" 2>&1 &
TR_PID=$!

# Start host-safe Camera2 NDK bridge (Back + Front cameras) and AAudio PCM sink
if [ -x "$BASE/bin/oneos-camera-bridge" ]; then
    "$BASE/bin/oneos-camera-bridge" --sock "$IPC_DIR/camera.sock" >> "$LOG" 2>&1 &
    CAM_PID=$!
fi
if [ -x "$BASE/bin/oneos-audio-sink" ]; then
    "$BASE/bin/oneos-audio-sink" --sock "$IPC_DIR/audio.sock" >> "$LOG" 2>&1 &
    AUD_PID=$!
fi

echo "ERVINOS_FULLSCREEN_ACTIVE=1 guest=$GUEST hz=${REFRESH_HZ} standby=${STANDBY} warm_resume=${WARM_RESUME} timeout=${TIMEOUT}s" | tee -a "$LOG"

# Capture one host-side physical display screenshot after 5s for ground-truth visual verification
(
    sleep 5
    if kill -0 "$PR_PID" 2>/dev/null; then
        /system/bin/screencap -p "$BASE/logs/host_live_capture.png" 2>/dev/null || true
    fi
) &

wait "$WD_PID" 2>/dev/null || true
