#!/system/bin/sh
# Mounts an isolated binderfs instance strictly under /data/adb/oneos-mi/run/binderfs.
# Never touches host /dev/binderfs or host servicemanager.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
BDIR="${1:-$BASE/run/binderfs}"

[ -L "$BDIR" ] && { echo "ERROR: $BDIR is a symlink" >&2; exit 3; }
mkdir -p "$BDIR"
chmod 0755 "$BDIR"

if awk -v p="$BDIR" '$5 == p' /proc/self/mountinfo | grep -q .; then
    echo "binderfs already mounted at $BDIR"
    exit 0
fi

"$BB" mount -t binder binder "$BDIR" -o stats=global,max=1048576
[ -c "$BDIR/binder-control" ] || { echo "ERROR: binder-control not created in $BDIR" >&2; exit 4; }
echo "binderfs mounted at $BDIR (binder-control ready)"
