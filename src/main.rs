mod adb;
mod audit;
mod redact;
mod runtime;

use adb::AdbClient;
use anyhow::Result;
use clap::{Parser, Subcommand};
use std::path::PathBuf;

#[derive(Parser)]
#[command(
    name = "oneos-mi",
    version,
    about = "ErvinOS — Zero-brick containerized multi-OS controller for Xiaomi Redmi Note 15 Pro 4G (charoite)"
)]
struct Cli {
    /// Optional ADB device serial/transport
    #[arg(short, long, global = true)]
    serial: Option<String>,

    #[command(subcommand)]
    command: Commands,
}

#[derive(Subcommand)]
enum Commands {
    /// Read-only hardware, kernel, namespace, binderfs, and HAL audit
    Audit {
        /// Output machine-readable JSON instead of human summary
        #[arg(long)]
        json: bool,
    },
    /// Deploy POSIX runtime scripts into /data/adb/oneos-mi/bin/ (SHA-256 verified)
    Deploy {
        /// Path to oneos-xiaomi repository root (default: current directory)
        #[arg(long, default_value = ".")]
        repo: PathBuf,
    },
    /// Run non-destructive isolated binderfs + mount-ns smoke test on device
    SmokeTest,
    /// Run non-destructive isolated 2nd servicemanager Binder IPC test on device
    IpcTest,
    /// Start a guest container (Phase 1 default: isolated virtual display mode)
    Start {
        /// Guest profile name under /data/adb/oneos-mi/guests/<name>
        guest: String,
        /// Launch mode: `virtual` (Phase 1, host screen untouched) or `fullscreen` (Phase 2)
        #[arg(long, default_value = "virtual")]
        mode: String,
        /// Auto-return watchdog timeout in seconds
        #[arg(long, default_value_t = 60)]
        timeout: u32,
        /// Target refresh rate in Hz for fullscreen mode (60, 90, or 120)
        #[arg(long, default_value_t = 120)]
        hz: u32,
        /// Perform Full Stop on return to HyperOS instead of keeping guest warm in <1s Standby
        #[arg(long)]
        cold_stop: bool,
        /// Verify fullscreen components without taking over screen or grabbing touch
        #[arg(long)]
        dry_run: bool,
    },
    /// Confirm active fullscreen session (disarms 60s auto-return; Vol+&Vol- 3s stays active)
    Confirm,
    /// Safely stop active guest container and release mounts/loops
    Stop,
    /// Pull redacted guest runtime logs, recent logcat, and dmesg to host
    Logs {
        #[arg(long, default_value = "logs")]
        out_dir: PathBuf,
    },
    /// Capture device/guest screenshot directly to host as PNG
    Screenshot {
        #[arg(long, default_value = "captures/screen.png")]
        out: PathBuf,
    },
    /// Stop all guest processes/mounts and remove /data/adb/oneos-mi completely
    Cleanup {
        /// Required confirmation flag
        #[arg(long)]
        yes: bool,
    },
}

fn main() -> Result<()> {
    let cli = Cli::parse();
    let adb = AdbClient::new(cli.serial);

    match cli.command {
        Commands::Audit { json } => {
            audit::run_audit(&adb, json)?;
        }
        Commands::Deploy { repo } => {
            runtime::deploy_runtime(&adb, &repo)?;
        }
        Commands::SmokeTest => {
            runtime::run_smoke_test(&adb)?;
        }
        Commands::IpcTest => {
            runtime::run_ipc_test(&adb)?;
        }
        Commands::Start {
            guest,
            mode,
            timeout,
            hz,
            cold_stop,
            dry_run,
        } => {
            runtime::start_guest(&adb, &guest, &mode, timeout, hz, !cold_stop, dry_run)?;
        }
        Commands::Confirm => {
            runtime::confirm_session(&adb)?;
        }
        Commands::Stop => {
            runtime::stop_guest(&adb)?;
        }
        Commands::Logs { out_dir } => {
            runtime::pull_logs(&adb, &out_dir)?;
        }
        Commands::Screenshot { out } => {
            runtime::capture_screenshot(&adb, &out)?;
        }
        Commands::Cleanup { yes } => {
            runtime::cleanup_all(&adb, yes)?;
        }
    }
    Ok(())
}
