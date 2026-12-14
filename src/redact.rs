/// Redacts sensitive device/personal identifiers from logs and audit outputs:
/// - IPv4 addresses
/// - MAC addresses
/// - 15-digit IMEI-like tokens
/// - Sensitive prop/key lines (serialno, imei, ssid, mac, token, bssid)
pub fn redact_pii(input: &str) -> String {
    input
        .lines()
        .map(redact_line)
        .collect::<Vec<_>>()
        .join("\n")
}

fn redact_line(line: &str) -> String {
    let lower = line.to_ascii_lowercase();
    for key in [
        "serialno",
        "imei",
        "meid",
        "bssid",
        "ssid",
        "macaddr",
        "wifi.interface.mac",
        "ro.ril.oem.imei",
        "token",
    ] {
        if lower.contains(key) {
            if let Some((lhs, _)) = line.split_once('=') {
                return format!("{lhs}=[REDACTED]");
            }
            if let Some((lhs, _)) = line.split_once(':') {
                return format!("{lhs}: [REDACTED]");
            }
        }
    }

    let step1 = redact_macs(line);
    let step2 = redact_ipv4(&step1);
    redact_long_digits(&step2)
}

fn redact_macs(s: &str) -> String {
    let bytes = s.as_bytes();
    if bytes.len() < 17 {
        return s.to_string();
    }
    let mut out = String::with_capacity(s.len());
    let mut i = 0;
    while i < bytes.len() {
        if i + 17 <= bytes.len() && is_mac_slice(&bytes[i..i + 17]) {
            out.push_str("[MAC]");
            i += 17;
        } else {
            out.push(bytes[i] as char);
            i += 1;
        }
    }
    out
}

fn is_mac_slice(b: &[u8]) -> bool {
    for idx in 0..17 {
        if idx % 3 == 2 {
            if b[idx] != b':' && b[idx] != b'-' {
                return false;
            }
        } else if !b[idx].is_ascii_hexdigit() {
            return false;
        }
    }
    true
}

fn redact_ipv4(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let tokens: Vec<&str> = s.split_inclusive(|c: char| !c.is_ascii_digit() && c != '.').collect();
    for tok in tokens {
        let trimmed = tok.trim_end_matches(|c: char| !c.is_ascii_digit() && c != '.');
        let suffix = &tok[trimmed.len()..];
        if is_ipv4(trimmed) {
            out.push_str("[IP]");
        } else {
            out.push_str(trimmed);
        }
        out.push_str(suffix);
    }
    out
}

fn is_ipv4(s: &str) -> bool {
    let parts: Vec<&str> = s.split('.').collect();
    if parts.len() != 4 {
        return false;
    }
    parts
        .iter()
        .all(|p| !p.is_empty() && p.len() <= 3 && p.parse::<u8>().is_ok())
}

fn redact_long_digits(s: &str) -> String {
    // Redact standalone 14-16 digit numeric runs (IMEI/IMSI), preserving HWC display IDs (>16 digits)
    let mut out = String::with_capacity(s.len());
    let mut run = String::new();
    for ch in s.chars() {
        if ch.is_ascii_digit() {
            run.push(ch);
        } else {
            flush_digits(&mut out, &mut run);
            out.push(ch);
        }
    }
    flush_digits(&mut out, &mut run);
    out
}

fn flush_digits(out: &mut String, run: &mut String) {
    if !run.is_empty() {
        if (14..=16).contains(&run.len()) {
            out.push_str("[REDACTED_ID]");
        } else {
            out.push_str(run);
        }
        run.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn redacts_ip_mac_imei_and_props() {
        let sample = "\
192.168.1.101:36969 device
ro.serialno=ABC123456
wifi_mac=aa:bb:cc:dd:ee:ff
device_num=359876543210987
Display 4627039422300187648 (HWC display 0)";
        let got = redact_pii(sample);
        assert!(!got.contains("192.168.1.101"));
        assert!(!got.contains("ABC123456"));
        assert!(!got.contains("aa:bb:cc:dd:ee:ff"));
        assert!(!got.contains("359876543210987"));
        assert!(got.contains("[IP]"));
        assert!(got.contains("[MAC]"));
        assert!(got.contains("[REDACTED]"));
        assert!(got.contains("[REDACTED_ID]"));
        // 19-digit HWC display ID should remain readable
        assert!(got.contains("4627039422300187648"));
    }
}
