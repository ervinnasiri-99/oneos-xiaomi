#!/system/bin/sh
# Complete zero-trace removal of /data/adb/oneos-mi.
# Refuses if any mount still exists under /data/adb/oneos-mi.

set -eu

BASE="/data/adb/oneos-mi"

if [ "${1:-}" != "--yes" ]; then
    echo "Refusing cleanup without --yes" >&2
    exit 2
fi

if [ -x "$BASE/bin/guest_stop.sh" ]; then
    /system/bin/sh "$BASE/bin/guest_stop.sh"
fi

if awk -v p="$BASE" '$5 == p || index($5, p "/") == 1' /proc/self/mountinfo | grep -q .; then
    echo "ABORT: mounts still active under $BASE; refusing rm -rf for safety." >&2
    exit 3
fi

rm -rf "$BASE"
echo "CLEANUP COMPLETE: $BASE removed cleanly. Host HyperOS 3 untouched."
