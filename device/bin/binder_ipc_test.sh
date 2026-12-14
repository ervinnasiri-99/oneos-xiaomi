#!/system/bin/sh
# Non-destructive isolated 2nd servicemanager test (Phase 1 IPC proof).
# - Does NOT touch host SELinux, host /dev/binderfs, host servicemanager, or HyperOS 3 UI.
# - Never invokes reboot.
# - Mounts a temporary binderfs under /data/adb/oneos-mi/run/ipc_binderfs,
#   bind-mounts it over /dev/binderfs ONLY inside a private `unshare -m` namespace,
#   starts a temporary `/system/bin/servicemanager`, queries `service list` inside
#   the isolated namespace, then kills it and unmounts cleanly.

set -eu

BASE="/data/adb/oneos-mi"
BB="/data/adb/ksu/bin/busybox"
BDIR="$BASE/run/ipc_binderfs"
LOG="$BASE/logs/ipc-test.log"

/system/bin/sh "$BASE/bin/preflight.sh"
mkdir -p "$BASE/logs" "$BDIR"
/system/bin/sh "$BASE/bin/binderfs_init.sh" "$BDIR"

# Ensure isolated binder nodes are accessible inside the private namespace
chmod 0666 "$BDIR/binder" "$BDIR/hwbinder" "$BDIR/vndbinder" 2>/dev/null || true

HOST_COUNT=$(/system/bin/service list 2>/dev/null | wc -l)
echo "HOST_SERVICE_LINES=$HOST_COUNT"

set +e
"$BB" unshare -m /system/bin/sh -c "
    set -u
    $BB mount --make-rprivate /
    $BB mount --bind '$BDIR' /dev/binderfs
    /system/bin/servicemanager > '$LOG' 2>&1 &
    SM_PID=\$!
    sleep 1
    if kill -0 \$SM_PID 2>/dev/null; then
        echo \"ISOLATED_SM_ALIVE=1 pid=\$SM_PID\"
        ISO_OUT=\$(timeout 3 /system/bin/service list 2>&1)
        ISO_RC=\$?
        ISO_LINES=\$(printf '%s\n' \"\$ISO_OUT\" | wc -l)
        echo \"ISOLATED_SERVICE_LIST_RC=\$ISO_RC lines=\$ISO_LINES\"
        printf '%s\n' \"\$ISO_OUT\" | head -n 10
        kill -TERM \$SM_PID 2>/dev/null || true
        sleep 0.3
        kill -KILL \$SM_PID 2>/dev/null || true
        wait \$SM_PID 2>/dev/null || true
    else
        echo 'ISOLATED_SM_ALIVE=0'
        cat '$LOG' 2>/dev/null | head -n 20
    fi
"
NS_RC=$?
set -e

"$BB" umount "$BDIR" 2>/dev/null || "$BB" umount -l "$BDIR" 2>/dev/null || true
rmdir "$BDIR" 2>/dev/null || true

HOST_AFTER=$(/system/bin/service list 2>/dev/null | wc -l)
LEFT=$(awk -v p="$BDIR" '$5 == p' /proc/self/mountinfo | wc -l)
echo "HOST_SERVICE_LINES_AFTER=$HOST_AFTER"
echo "REMAINING_IPC_MOUNTS=$LEFT"
echo "IPC_TEST_DONE rc=$NS_RC"
