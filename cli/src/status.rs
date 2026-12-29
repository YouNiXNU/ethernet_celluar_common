// SPDX-License-Identifier: AGPL-3.0-only
//! Minimal zero-dependency reader & formatter for /var/run/cellulard.status JSON.

use std::collections::BTreeMap;

#[derive(Debug, Default)]
pub struct FlatJson(pub BTreeMap<String, String>);

impl FlatJson {
    pub fn get_str(&self, key: &str) -> &str {
        self.0.get(key).map(|s| s.as_str()).unwrap_or("")
    }
    pub fn get_u64(&self, key: &str) -> u64 {
        self.get_str(key).parse::<u64>().unwrap_or(0)
    }
    pub fn get_i64(&self, key: &str) -> i64 {
        self.get_str(key).parse::<i64>().unwrap_or(0)
    }
    pub fn get_bool(&self, key: &str) -> bool {
        self.get_str(key) == "true"
    }
}

pub fn parse_flat_json(input: &str) -> Result<FlatJson, String> {
    let mut map = BTreeMap::new();
    let trimmed = input.trim();
    if !trimmed.starts_with('{') || !trimmed.ends_with('}') {
        return Err("invalid JSON object".to_string());
    }
    let inner = &trimmed[1..trimmed.len() - 1];
    let bytes = inner.as_bytes();
    let mut i = 0usize;
    let skip_ws = |idx: &mut usize| {
        while *idx < bytes.len() && bytes[*idx].is_ascii_whitespace() {
            *idx += 1;
        }
    };
    let read_str = |idx: &mut usize| -> Result<String, String> {
        if *idx >= bytes.len() || bytes[*idx] != b'"' {
            return Err("expected '\"'".to_string());
        }
        *idx += 1;
        let mut out = String::new();
        while *idx < bytes.len() {
            let c = bytes[*idx];
            *idx += 1;
            if c == b'"' {
                return Ok(out);
            }
            if c == b'\\' && *idx < bytes.len() {
                let esc = bytes[*idx];
                *idx += 1;
                out.push(match esc {
                    b'"' => '"',
                    b'\\' => '\\',
                    b'n' => '\n',
                    b'r' => '\r',
                    b't' => '\t',
                    other => other as char,
                });
            } else if c & 0x80 != 0 {
                let start = *idx - 1;
                let rest = &inner[start..];
                if let Some(ch) = rest.chars().next() {
                    out.push(ch);
                    *idx = start + ch.len_utf8();
                } else {
                    out.push('\u{FFFD}');
                }
            } else {
                out.push(c as char);
            }
        }
        Err("unterminated string".to_string())
    };

    while i < bytes.len() {
        skip_ws(&mut i);
        if i >= bytes.len() {
            break;
        }
        if bytes[i] == b',' {
            i += 1;
            continue;
        }
        let key = read_str(&mut i)?;
        skip_ws(&mut i);
        if i >= bytes.len() || bytes[i] != b':' {
            return Err("expected ':'".to_string());
        }
        i += 1;
        skip_ws(&mut i);
        let val = if i < bytes.len() && bytes[i] == b'"' {
            read_str(&mut i)?
        } else {
            let start = i;
            while i < bytes.len() && bytes[i] != b',' && !bytes[i].is_ascii_whitespace() {
                i += 1;
            }
            inner[start..i].to_string()
        };
        map.insert(key, val);
    }
    Ok(FlatJson(map))
}

fn non_empty_or<'a>(s: &'a str, fallback: &'a str) -> &'a str {
    if s.is_empty() { fallback } else { s }
}

pub fn print_human_status(j: &FlatJson) {
    println!("Cellular Status ({})", non_empty_or(j.get_str("phase"), "unknown"));
    println!("  Interface      : {}", non_empty_or(j.get_str("ifname"), "unavailable"));
    println!("  Primary Rank   : {} (Wi-Fi preferred)", non_empty_or(j.get_str("primary_rank"), "Last"));
    println!(
        "  Modem Ready    : powered={} ready={} qrtr_up={} services={} wan_ready={}",
        j.get_u64("modem_powered"),
        j.get_u64("modem_ready"),
        j.get_u64("qrtr_up"),
        j.get_u64("qrtr_services"),
        j.get_u64("wan_ready")
    );
    println!("  Revision       : {}", non_empty_or(j.get_str("revision"), "unavailable"));
    println!("  IMEI           : {}", non_empty_or(j.get_str("imei"), "unavailable"));
    if !j.get_str("imeisv").is_empty() {
        println!("  IMEISV         : {}", j.get_str("imeisv"));
    }
    if !j.get_str("meid").is_empty() {
        println!("  MEID           : {}", j.get_str("meid"));
    }
    println!("  Phone (MSISDN) : {}", non_empty_or(j.get_str("msisdn"), "unavailable"));
    println!(
        "  SIM            : cards={} state={}",
        j.get_u64("sim_cards"),
        crate::qmi::sim_state_name(j.get_u64("sim_state") as u8)
    );
    let op = j.get_str("operator");
    let mcc = j.get_u64("mcc");
    let mnc = j.get_u64("mnc");
    println!(
        "  Network        : {} ps_attach={} rat={} plmn={:03}-{:02} operator={}",
        crate::qmi::reg_state_name(j.get_u64("nas_reg_state") as u8),
        j.get_u64("nas_ps_attach"),
        crate::qmi::rat_name(j.get_u64("nas_rat") as u8),
        mcc,
        mnc,
        non_empty_or(op, "unavailable")
    );
    if j.get_bool("has_lte_signal") {
        println!(
            "  LTE Signal     : RSSI={} dBm, RSRP={} dBm, RSRQ={} dB, SNR={:.1} dB",
            j.get_i64("lte_rssi_dbm"),
            j.get_i64("lte_rsrp_dbm"),
            j.get_i64("lte_rsrq_db"),
            (j.get_i64("lte_snr_tenth_db") as f64) / 10.0
        );
    }
    if j.get_bool("has_nr5g_signal") {
        println!(
            "  NR5G Signal    : RSRP={} dBm, RSRQ={} dB, SNR={:.1} dB",
            j.get_i64("nr5g_rsrp_dbm"),
            j.get_i64("nr5g_rsrq_db"),
            (j.get_i64("nr5g_snr_tenth_db") as f64) / 10.0
        );
    }
    println!(
        "  Link           : up={} mtu={} ipv4={} gw={} session={}",
        j.get_u64("eth_link_up"),
        j.get_u64("eth_mtu"),
        non_empty_or(j.get_str("ipv4_addr"), "unavailable"),
        non_empty_or(j.get_str("ipv4_gw"), "unavailable"),
        j.get_bool("session_published")
    );
    if j.get_bool("has_ipv6") || !j.get_str("ipv6_state").is_empty() {
        let pfx = j.get_u64("ipv6_prefix_len");
        let addr6 = non_empty_or(j.get_str("ipv6_addr"), "unavailable");
        println!(
            "  IPv6           : state={} addr={}/{} gw={}",
            non_empty_or(j.get_str("ipv6_state"), "idle"),
            addr6,
            pfx,
            non_empty_or(j.get_str("ipv6_gw"), "unavailable")
        );
    }
    println!(
        "  Counters       : tx={} rx={} arp_replies={} nd_replies={}",
        j.get_u64("eth_tx_packets"),
        j.get_u64("eth_rx_packets"),
        j.get_u64("eth_arp_replies"),
        j.get_u64("eth_nd_replies")
    );
}

pub fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {}
            c => out.push(c),
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_sample_status_json() {
        let sample = r#"{
  "phase": "connected",
  "ifname": "en1",
  "primary_rank": "Last",
  "imei": "000000000000000",
  "msisdn": "+8613800138000",
  "lte_rssi_dbm": -67,
  "has_lte_signal": true,
  "eth_tx_packets": 42
}"#;
        let j = parse_flat_json(sample).unwrap();
        assert_eq!(j.get_str("ifname"), "en1");
        assert_eq!(j.get_str("primary_rank"), "Last");
        assert_eq!(j.get_str("imei"), "000000000000000");
        assert_eq!(j.get_str("msisdn"), "+8613800138000");
        assert_eq!(j.get_i64("lte_rssi_dbm"), -67);
        assert!(j.get_bool("has_lte_signal"));
        assert_eq!(j.get_u64("eth_tx_packets"), 42);
    }

    #[test]
    fn parse_utf8_and_ipv6_and_escaped_quotes() {
        let sample = r#"{
  "phase": "connected",
  "operator": "中国电信 \"5G\"",
  "has_ipv6": true,
  "ipv6_state": "active",
  "ipv6_addr": "2001:db8::2",
  "ipv6_prefix_len": 64,
  "ipv6_gw": "2001:db8::1"
}"#;
        let j = parse_flat_json(sample).unwrap();
        assert_eq!(j.get_str("operator"), "中国电信 \"5G\"");
        assert!(j.get_bool("has_ipv6"));
        assert_eq!(j.get_str("ipv6_state"), "active");
        assert_eq!(j.get_str("ipv6_addr"), "2001:db8::2");
        assert_eq!(j.get_u64("ipv6_prefix_len"), 64);
    }
}
