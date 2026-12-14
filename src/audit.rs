use crate::adb::AdbClient;
use crate::redact::redact_pii;
use anyhow::Result;
use serde::Serialize;

#[derive(Debug, Serialize)]
pub struct AuditReport {
    pub device: String,
    pub model: String,
    pub manufacturer: String,
    pub android_release: String,
    pub sdk_int: String,
    pub hyperos_version: String,
    pub kernel: String,
    pub selinux: String,
    pub ksu_version: String,
    pub soc_platform: String,
    pub vendor_api_level: String,
    pub display_size: String,
    pub data_avail: String,
    pub busybox_ok: bool,
    pub missing_applets: Vec<String>,
    pub resetprop_ok: bool,
    pub getevent_ok: bool,
    pub binderfs_ok: bool,
    pub mount_ns_ok: bool,
    pub uts_ns_ok: bool,
    pub net_ns_ok: bool,
    pub pid_ns_ok: bool,
    pub user_ns_ok: bool,
    pub composer_aidl_ok: bool,
    pub zygote_services: Vec<String>,
    pub ready_for_phase1: bool,
}

const AUDIT_SCRIPT: &str = r#"
echo "DEVICE=$(getprop ro.product.device)"
echo "MODEL=$(getprop ro.product.model)"
echo "MFR=$(getprop ro.product.manufacturer)"
echo "REL=$(getprop ro.build.version.release)"
echo "SDK=$(getprop ro.build.version.sdk)"
echo "HYPEROS=$(getprop ro.system.build.version.incremental)"
echo "KERNEL=$(uname -r)"
echo "SELINUX=$(getenforce)"
echo "KSU=$(ksud -V 2>/dev/null || echo none)"
echo "SOC=$(getprop ro.board.platform)"
echo "VAPI=$(getprop ro.vendor.api_level)"
echo "WMSIZE=$(wm size 2>/dev/null | head -n 1 | awk '{print $NF}')"
echo "DATAAVAIL=$(df -h /data 2>/dev/null | tail -n 1 | awk '{print $4}')"

BB=/data/adb/ksu/bin/busybox
MISSING=""
if [ -x "$BB" ]; then
  for a in sh mount umount losetup unshare nsenter pivot_root setsid awk grep sed; do
    "$BB" --list 2>/dev/null | grep -qx "$a" || MISSING="$MISSING $a"
  done
  echo "BB_OK=1"
else
  echo "BB_OK=0"
  MISSING="all"
fi
echo "MISSING_APPLETS=$MISSING"

[ -x /data/adb/ksu/bin/resetprop ] && echo "RP_OK=1" || echo "RP_OK=0"
command -v getevent >/dev/null 2>&1 && echo "GETEVENT_OK=1" || echo "GETEVENT_OK=0"
[ -c /dev/binderfs/binder-control ] && echo "BINDERFS_OK=1" || echo "BINDERFS_OK=0"

unshare --mount true 2>/dev/null && echo "MNT_NS=1" || echo "MNT_NS=0"
unshare --uts true 2>/dev/null && echo "UTS_NS=1" || echo "UTS_NS=0"
unshare --net true 2>/dev/null && echo "NET_NS=1" || echo "NET_NS=0"
if [ -f /proc/config.gz ]; then
  zcat /proc/config.gz | grep -qx 'CONFIG_PID_NS=y' && echo "PID_NS=1" || echo "PID_NS=0"
  zcat /proc/config.gz | grep -qx 'CONFIG_USER_NS=y' && echo "USER_NS=1" || echo "USER_NS=0"
else
  echo "PID_NS=0"
  echo "USER_NS=0"
fi

service list 2>/dev/null | grep -q 'android.hardware.graphics.composer3.IComposer/default' && echo "COMPOSER3=1" || echo "COMPOSER3=0"
ZYG=$(getprop | grep -E '\[init\.svc\.zygote' | sed 's/.*\[init\.svc\.\([^]]*\)\].*/\1/' | tr '\n' ',' | sed 's/,$//')
echo "ZYGOTE=$ZYG"
"#;

pub fn run_audit(adb: &AdbClient, json: bool) -> Result<AuditReport> {
    let raw = adb.su_script(AUDIT_SCRIPT)?;
    let clean = redact_pii(&raw);
    let report = parse_audit(&clean);

    if json {
        println!("{}", serde_json::to_string_pretty(&report)?);
    } else {
        print_human_report(&report);
    }
    Ok(report)
}

pub fn parse_audit(output: &str) -> AuditReport {
    let mut map = std::collections::HashMap::<String, String>::new();
    for line in output.lines() {
        if let Some((k, v)) = line.split_once('=') {
            map.insert(k.trim().to_string(), v.trim().to_string());
        }
    }
    let get = |k: &str| map.get(k).cloned().unwrap_or_default();
    let flag = |k: &str| get(k) == "1";

    let missing_applets: Vec<String> = get("MISSING_APPLETS")
        .split_whitespace()
        .map(String::from)
        .collect();
    let busybox_ok = flag("BB_OK") && missing_applets.is_empty();
    let resetprop_ok = flag("RP_OK");
    let getevent_ok = flag("GETEVENT_OK");
    let binderfs_ok = flag("BINDERFS_OK");
    let mount_ns_ok = flag("MNT_NS");
    let composer_aidl_ok = flag("COMPOSER3");

    let zygote_services = get("ZYGOTE")
        .split(',')
        .filter(|s| !s.is_empty())
        .map(String::from)
        .collect();

    let ready_for_phase1 = busybox_ok && resetprop_ok && binderfs_ok && mount_ns_ok;

    AuditReport {
        device: get("DEVICE"),
        model: get("MODEL"),
        manufacturer: get("MFR"),
        android_release: get("REL"),
        sdk_int: get("SDK"),
        hyperos_version: get("HYPEROS"),
        kernel: get("KERNEL"),
        selinux: get("SELINUX"),
        ksu_version: get("KSU"),
        soc_platform: get("SOC"),
        vendor_api_level: get("VAPI"),
        display_size: get("WMSIZE"),
        data_avail: get("DATAAVAIL"),
        busybox_ok,
        missing_applets,
        resetprop_ok,
        getevent_ok,
        binderfs_ok,
        mount_ns_ok,
        uts_ns_ok: flag("UTS_NS"),
        net_ns_ok: flag("NET_NS"),
        pid_ns_ok: flag("PID_NS"),
        user_ns_ok: flag("USER_NS"),
        composer_aidl_ok,
        zygote_services,
        ready_for_phase1,
    }
}

fn print_human_report(r: &AuditReport) {
    let ok = |b: bool| if b { "OK" } else { "NO" };
    println!("=== oneos-mi Read-Only Device Audit ===");
    println!("Device      : {} {} ({})", r.manufacturer, r.model, r.device);
    println!(
        "OS / SDK    : Android {} (SDK {}) / {}",
        r.android_release, r.sdk_int, r.hyperos_version
    );
    println!("Kernel      : {}", r.kernel);
    println!("SoC / VAPI  : {} (vendor API {})", r.soc_platform, r.vendor_api_level);
    println!("Display     : {} | /data avail: {}", r.display_size, r.data_avail);
    println!("Root/SELinux: {} | SELinux={}", r.ksu_version, r.selinux);
    println!(
        "Tools       : busybox={} resetprop={} getevent={}",
        ok(r.busybox_ok),
        ok(r.resetprop_ok),
        ok(r.getevent_ok)
    );
    println!(
        "Namespaces  : mount={} uts={} net={} pid={} user={}",
        ok(r.mount_ns_ok),
        ok(r.uts_ns_ok),
        ok(r.net_ns_ok),
        ok(r.pid_ns_ok),
        ok(r.user_ns_ok)
    );
    println!(
        "IPC / HAL   : binderfs={} composer3={} zygote={:?}",
        ok(r.binderfs_ok),
        ok(r.composer_aidl_ok),
        r.zygote_services
    );
    println!(
        "Phase 1 Gate: {}",
        if r.ready_for_phase1 {
            "PASS (ready for isolated binderfs + mount-ns)"
        } else {
            "FAIL (missing prerequisite)"
        }
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_charoite_audit_pass() {
        let sample = "\
DEVICE=charoite
MODEL=25100RA69G
MFR=Xiaomi
REL=16
SDK=36
HYPEROS=OS3.0.302.0.WPFTRXM
KERNEL=6.12.30-android16
SELINUX=Enforcing
KSU=ksud 3.4.2
SOC=mt6789
VAPI=31
WMSIZE=1080x2392
DATAAVAIL=172G
BB_OK=1
MISSING_APPLETS=
RP_OK=1
GETEVENT_OK=1
BINDERFS_OK=1
MNT_NS=1
UTS_NS=1
NET_NS=1
PID_NS=0
USER_NS=0
COMPOSER3=1
ZYGOTE=zygote,zygote_secondary";
        let r = parse_audit(sample);
        assert!(r.ready_for_phase1);
        assert!(r.busybox_ok);
        assert!(r.binderfs_ok);
        assert_eq!(r.zygote_services, vec!["zygote", "zygote_secondary"]);
    }
}
