use anyhow::{bail, Context, Result};
use std::io::Write;
use std::path::Path;
use std::process::{Command, Stdio};

#[derive(Debug, Clone)]
pub struct AdbClient {
    serial: Option<String>,
}

impl AdbClient {
    pub fn new(serial: Option<String>) -> Self {
        Self { serial }
    }

    fn base_cmd(&self) -> Command {
        let mut cmd = Command::new("adb");
        if let Some(ref s) = self.serial {
            cmd.arg("-s").arg(s);
        }
        cmd
    }

    /// Runs a POSIX shell script on the device as root via `adb shell su` stdin pipe.
    /// Avoids all host shell quoting/escaping issues on Windows PowerShell.
    pub fn su_script(&self, script: &str) -> Result<String> {
        let mut child = self
            .base_cmd()
            .args(["shell", "su"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .context("Failed to spawn `adb shell su` — is adb in PATH and device connected?")?;

        if let Some(mut stdin) = child.stdin.take() {
            stdin
                .write_all(script.as_bytes())
                .context("Failed to write script to `adb shell su` stdin")?;
            if !script.ends_with('\n') {
                stdin.write_all(b"\n")?;
            }
        }

        let output = child
            .wait_with_output()
            .context("Failed waiting for `adb shell su`")?;

        let stdout = String::from_utf8_lossy(&output.stdout).replace("\r\n", "\n");
        let stderr = String::from_utf8_lossy(&output.stderr).replace("\r\n", "\n");

        if !output.status.success() {
            bail!(
                "adb shell su failed (exit {:?}):\nstdout: {}\nstderr: {}",
                output.status.code(),
                stdout.trim(),
                stderr.trim()
            );
        }
        Ok(stdout)
    }

    /// Runs `adb exec-out <args>` and returns raw bytes (ideal for screencap PNG).
    pub fn exec_out(&self, args: &[&str]) -> Result<Vec<u8>> {
        let mut cmd = self.base_cmd();
        cmd.arg("exec-out").args(args);
        let output = cmd.output().context("Failed to run `adb exec-out`")?;
        if !output.status.success() {
            let stderr = String::from_utf8_lossy(&output.stderr);
            bail!(
                "adb exec-out failed (exit {:?}): {}",
                output.status.code(),
                stderr.trim()
            );
        }
        Ok(output.stdout)
    }

    /// Pushes a local file to a staging path on device.
    pub fn push(&self, local: &Path, remote: &str) -> Result<()> {
        let output = self
            .base_cmd()
            .arg("push")
            .arg(local)
            .arg(remote)
            .output()
            .with_context(|| format!("Failed to push {} -> {}", local.display(), remote))?;
        if !output.status.success() {
            let stderr = String::from_utf8_lossy(&output.stderr);
            bail!("adb push failed: {}", stderr.trim());
        }
        Ok(())
    }
}
