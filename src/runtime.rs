use crate::adb::AdbClient;
use crate::redact::redact_pii;
use anyhow::{bail, Context, Result};
use sha2::{Digest, Sha256};
use std::fs;
use std::path::{Path, PathBuf};

pub const DEVICE_ROOT: &str = "/data/adb/oneos-mi";
pub const DEVICE_BIN: &str = "/data/adb/oneos-mi/bin";

const RUNTIME_SCRIPTS: &[&str] = &[
    "preflight.sh",
    "binderfs_init.sh",
    "guest_prepare.sh",
    "guest_start_virtual.sh",
    "guest_start_fullscreen.sh",
    "standby_detach.sh",
    "guest_stop.sh",
    "cleanup.sh",
    "smoke_test.sh",
    "binder_ipc_test.sh",
];

fn sha256_hex(bytes: &[u8]) -> String {
    let mut hasher = Sha256::new();
    hasher.update(bytes);
    format!("{:x}", hasher.finalize())
}

/// Deploys `device/bin/*.sh` into `/data/adb/oneos-mi/bin/` with SHA-256 verification.
pub fn deploy_runtime(adb: &AdbClient, repo_dir: &Path) -> Result<()> {
    let local_bin = repo_dir.join("device").join("bin");
    if !local_bin.is_dir() {
        bail!("Local device runtime dir not found: {}", local_bin.display());
    }

    adb.su_script(&format!(
        "mkdir -p {DEVICE_BIN} {DEVICE_ROOT}/guests {DEVICE_ROOT}/run {DEVICE_ROOT}/logs\nchmod 0700 {DEVICE_ROOT}"
    ))?;

    for name in RUNTIME_SCRIPTS {
        let local_file = local_bin.join(name);
        let bytes = fs::read(&local_file)
            .with_context(|| format!("Failed to read {}", local_file.display()))?;
        // Normalize CRLF -> LF before hashing and deploying to Android
        let lf_bytes: Vec<u8> = bytes
            .iter()
            .copied()
            .filter(|&b| b != b'\r')
            .collect();
        let expected = sha256_hex(&lf_bytes);

        let tmp_local = std::env::temp_dir().join(format!("oneos-mi-{name}"));
        fs::write(&tmp_local, &lf_bytes)?;
        let stage_remote = format!("/data/local/tmp/.oneos_stage_{name}");
        adb.push(&tmp_local, &stage_remote)?;
        let _ = fs::remove_file(&tmp_local);

        let install_cmd = format!(
            "mv -f {stage_remote} {DEVICE_BIN}/{name}\nchmod 0755 {DEVICE_BIN}/{name}\nchown 0:0 {DEVICE_BIN}/{name}\nsha256sum {DEVICE_BIN}/{name} | awk '{{print $1}}'"
        );
        let actual = adb.su_script(&install_cmd)?.trim().to_string();
        if actual != expected {
            bail!(
                "SHA-256 mismatch for {name}: expected {expected}, got {actual}"
            );
        }
        println!("[OK] deployed {DEVICE_BIN}/{name} (sha256: {}..)", &expected[..12]);
    }

    // Deploy compiled ARM64 native helpers if present
    for bin_name in [
        "oneos-headless-composer3",
        "oneos-zygote-launcher",
        "oneos-prop-sink",
        "oneos-apex-stub",
        "oneos-bpf-clone",
        "oneos-watchdog",
        "oneos-touch-router",
        "oneos-display-presenter",
        "oneos-input-injector",
        "oneos-camera-bridge",
        "oneos-camera-provider",
        "oneos-audio-sink",
        "oneos-prop-patch",
        "oneos-net-agent.dex",
    ] {
        let local_bin = repo_dir
            .join("device")
            .join("native")
            .join("out")
            .join(bin_name);
        if local_bin.is_file() {
            let bytes = fs::read(&local_bin)
                .with_context(|| format!("Failed to read {}", local_bin.display()))?;
            let expected = sha256_hex(&bytes);
            let stage_remote = format!("/data/local/tmp/.oneos_stage_{bin_name}");
            adb.push(&local_bin, &stage_remote)?;
            let actual = adb
                .su_script(&format!(
                    "mv -f {stage_remote} {DEVICE_BIN}/{bin_name}\nchmod 0755 {DEVICE_BIN}/{bin_name}\nchown 0:0 {DEVICE_BIN}/{bin_name}\nsha256sum {DEVICE_BIN}/{bin_name} | awk '{{print $1}}'"
                ))?
                .trim()
                .to_string();
            if actual != expected {
                bail!("SHA-256 mismatch for {bin_name}: expected {expected}, got {actual}");
            }
            println!(
                "[OK] deployed {DEVICE_BIN}/{bin_name} (sha256: {}..)",
                &expected[..12]
            );
        }
    }
    Ok(())
}

/// Runs the non-destructive isolated binderfs + mount-ns smoke test on device.
pub fn run_smoke_test(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/smoke_test.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

/// Runs the non-destructive isolated 2nd servicemanager IPC test on device.
pub fn run_ipc_test(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/binder_ipc_test.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn start_guest(
    adb: &AdbClient,
    guest: &str,
    mode: &str,
    timeout_secs: u32,
    refresh_hz: u32,
    standby: bool,
    dry_run: bool,
) -> Result<()> {
    validate_guest_name(guest)?;
    match mode {
        "virtual" => {
            let cmd = format!(
                "ONEOS_GUEST={guest} ONEOS_TIMEOUT={timeout_secs} /system/bin/sh {DEVICE_BIN}/guest_start_virtual.sh"
            );
            let out = adb.su_script(&cmd)?;
            println!("{}", redact_pii(&out));
        }
        "fullscreen" => {
            let dry = if dry_run { 1 } else { 0 };
            let sb = if standby { 1 } else { 0 };
            let cmd = format!(
                "ONEOS_GUEST={guest} ONEOS_TIMEOUT={timeout_secs} ONEOS_REFRESH_HZ={refresh_hz} ONEOS_STANDBY={sb} ONEOS_DRY_RUN={dry} /system/bin/sh {DEVICE_BIN}/guest_start_fullscreen.sh"
            );
            let out = adb.su_script(&cmd)?;
            println!("{}", redact_pii(&out));
        }
        other => bail!("Unsupported mode `{other}`. Use `virtual` or `fullscreen`."),
    }
    Ok(())
}

pub fn confirm_session(adb: &AdbClient) -> Result<()> {
    adb.su_script(&format!(
        "mkdir -p {DEVICE_ROOT}/run && touch {DEVICE_ROOT}/run/watchdog.confirm && echo WATCHDOG_CONFIRM_WRITTEN=1"
    ))?;
    println!("[OK] fullscreen session confirmed (60s timer disarmed; Vol+ & Vol- 3s remains active)");
    Ok(())
}

pub fn stop_guest(adb: &AdbClient) -> Result<()> {
    let out = adb.su_script(&format!("/system/bin/sh {DEVICE_BIN}/guest_stop.sh"))?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn pull_logs(adb: &AdbClient, out_dir: &Path) -> Result<PathBuf> {
    fs::create_dir_all(out_dir)?;
    let script = format!(
        "echo '=== ONEOS RUNTIME LOGS ==='\nfor f in {DEVICE_ROOT}/logs/*.log; do [ -f \"$f\" ] && echo \"--- $f ---\" && tail -n 200 \"$f\"; done\necho '=== RECENT LOGCAT (ERROR/WARN) ==='\n/system/bin/logcat -d -t 150 *:W 2>/dev/null || true\necho '=== RECENT DMESG ==='\ndmesg | tail -n 80 2>/dev/null || true"
    );
    let raw = adb.su_script(&script)?;
    let redacted = redact_pii(&raw);
    let out_file = out_dir.join("oneos-mi-session.log");
    fs::write(&out_file, &redacted)?;
    println!("[OK] saved redacted logs -> {}", out_file.display());
    Ok(out_file)
}

pub fn capture_screenshot(adb: &AdbClient, out_path: &Path) -> Result<()> {
    if let Some(parent) = out_path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)?;
        }
    }
    let png = adb.exec_out(&["screencap", "-p"])?;
    if png.len() < 8 || &png[0..8] != b"\x89PNG\r\n\x1a\n" {
        bail!("Device did not return a valid PNG stream (got {} bytes)", png.len());
    }
    fs::write(out_path, &png)?;
    println!("[OK] screenshot saved -> {} ({} bytes)", out_path.display(), png.len());
    Ok(())
}

pub fn cleanup_all(adb: &AdbClient, confirm: bool) -> Result<()> {
    if !confirm {
        bail!("Refusing to remove {DEVICE_ROOT} without `--yes`. Re-run with `oneos-mi cleanup --yes`.");
    }
    let script = format!(
        "if [ -x {DEVICE_BIN}/cleanup.sh ]; then /system/bin/sh {DEVICE_BIN}/cleanup.sh --yes; else rm -rf {DEVICE_ROOT}; fi"
    );
    let out = adb.su_script(&script)?;
    println!("{}", redact_pii(&out));
    Ok(())
}

pub fn validate_guest_name(name: &str) -> Result<()> {
    if name.is_empty()
        || name.len() > 32
        || !name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_')
    {
        bail!("Invalid guest name `{name}` (use only [a-zA-Z0-9_-], max 32 chars)");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_path_traversal_guest_names() {
        assert!(validate_guest_name("aosp16").is_ok());
        assert!(validate_guest_name("pixel-16_beta").is_ok());
        assert!(validate_guest_name("../data").is_err());
        assert!(validate_guest_name("aosp/16").is_err());
        assert!(validate_guest_name("").is_err());
    }
}
