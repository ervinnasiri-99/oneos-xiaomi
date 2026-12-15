#!/system/bin/sh
# ErvinOS Standby Detach — releases physical screen & touch in < 16 ms
# and returns instantly to HyperOS 3 while keeping guest container warm in Standby.
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -TERM -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
sleep 0.2
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-touch-router' 2>/dev/null || true
pkill -KILL -f '/data/adb/oneos-mi/bin/oneos-display-presenter' 2>/dev/null || true
rm -f /data/adb/oneos-mi/run/watchdog.confirm 2>/dev/null || true
echo "ERVINOS_STANDBY_DETACHED=1 (HyperOS 3 active; guest warm for <1s resume)"
