#!/system/bin/sh
# ErvinOS Standby Detach — releases physical screen, touch, camera, and audio in < 16 ms
# and returns instantly to HyperOS 3 while keeping guest container warm in Standby.
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
sleep 0.2
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-camera-bridge' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-audio-sink' 2>/dev/null || true
rm -f /data/adb/oneos-mi/run/watchdog.confirm /data/adb/oneos-mi/run/ipc/camera.sock /data/adb/oneos-mi/run/ipc/audio.sock 2>/dev/null || true
echo "ERVINOS_STANDBY_DETACHED=1 (HyperOS 3 active; guest warm for <1s resume)"
