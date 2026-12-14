# Security & Zero-Brick Policy

`oneos-xiaomi` follows strict zero-brick engineering invariants:

1. **No Partition Writes:** Never invokes `fastboot`, `dd` to block devices, or writes to `/dev/block/by-name/*`.
2. **Read-Only Host Partitions:** `/system`, `/vendor`, `/product`, `/system_ext`, and `/odm` are never remounted read-write.
3. **Single-Directory Containment:** All runtime state lives exclusively under `/data/adb/oneos-mi/`.
   - Emergency recovery: `adb shell su -c "rm -rf /data/adb/oneos-mi"` + reboot.
4. **No Persistent Boot Hooks:** No files are placed in `/data/adb/post-fs-data.d` or `/data/adb/service.d` during experimental phases.
5. **Symlink & Escape Guards:** Before any `chown`, `chmod`, `rm`, or bind mount under `/data/adb/oneos-mi/`, every path component is verified not to be a symlink, and `/proc/sysrq-trigger` is masked with `/dev/null` inside guest namespaces.
6. **PII Redaction:** `oneos-mi audit` and `oneos-mi logs` automatically strip/redact serial numbers, IPv4 addresses, MAC addresses, IMEIs, and Wi-Fi SSIDs before saving or printing output.
7. **Locked Bootloader & Temp-Root Hard Invariants:**
   - **Never** write to `persist.*` system properties or modify host `/data/property`.
   - **Never** expose host `gatekeeper`, `weaver`, `keystore2`, `vold`, or `/data/system*` to any guest container.
   - **Always** isolate guest Binder IPC via its own `binderfs` mount under `/data/adb/oneos-mi/run/binderfs` (verified major 505, separate minor nodes) so a guest cannot reach host `servicemanager` or corrupt host lockscreen/encryption slots.
   - A normal device reboot immediately drops temp root and boots untouched stock HyperOS 3.
8. **No-Reboot Policy (Temp-Root Preservation):**
   - `oneos-mi` scripts and CLI **never** invoke `reboot`, `svc power reboot`, or `sys.powerctl`.
   - Phase 1 runs strictly in isolated `binderfs` + `VirtualDisplay` mode so host HyperOS 3 stays alive and untouched without ever needing a reboot.
