// SPDX-License-Identifier: AGPL-3.0-only
//! Standalone Rust CLI (cellctl) to inspect cellular modem IMEI, MSISDN,
//! SIM state, registration, and signal strength via CellularModemControl
//! or the cellulard status JSON interface.

mod iokit;
mod qmi;
mod status;

use std::env;
use std::fs;
use std::process;

const DEFAULT_STATUS_FILE: &str = "/var/run/cellulard.status";

fn usage() {
    eprintln!(
        "cellctl - standalone cellular status & QMI CLI\n\
         \n\
         USAGE:\n\
         \tcellctl status [--status-file PATH] [--json]\n\
         \tcellctl query [--json] [--timeout-ms N]\n\
         \tcellctl decode-qmi <rev|msisdn|ids|uim|nas|signal> <hex>\n"
    );
}

fn decode_qmi_cmd(kind: &str, hex: &str) -> Result<(), String> {
    let raw = qmi::parse_hex(hex)?;
    let msg = qmi::parse_msg(&raw).ok_or_else(|| "malformed QMI SDU or TLV framing".to_string())?;
    let res = qmi::result_code(&msg).unwrap_or(0xffff);
    match kind {
        "rev" => {
            let rev = qmi::parse_ascii_tlv01(&msg).unwrap_or_default();
            println!("{{\"result\":{res},\"revision\":\"{}\"}}", status::json_escape(&rev));
        }
        "msisdn" => {
            let num = qmi::parse_ascii_tlv01(&msg).unwrap_or_default();
            println!("{{\"result\":{res},\"msisdn\":\"{}\"}}", status::json_escape(&num));
        }
        "ids" => {
            let ids = qmi::parse_device_ids(&msg).unwrap_or_default();
            println!(
                "{{\"result\":{res},\"imei\":\"{}\",\"imeisv\":\"{}\",\"meid\":\"{}\",\"esn\":\"{}\"}}",
                status::json_escape(&ids.imei),
                status::json_escape(&ids.imeisv),
                status::json_escape(&ids.meid),
                status::json_escape(&ids.esn),
            );
        }
        "uim" => {
            let u = qmi::parse_uim_cards(&msg).unwrap_or_default();
            println!(
                "{{\"result\":{res},\"cards\":{},\"state\":\"{}\",\"error\":{},\"app_state\":{}}}",
                u.num_cards,
                qmi::sim_state_name(u.first_card_state),
                u.first_card_error,
                u.first_app_state,
            );
        }
        "nas" => {
            let n = qmi::parse_nas_serving(&msg).unwrap_or_default();
            println!(
                "{{\"result\":{res},\"reg_state\":\"{}\",\"cs_attach\":{},\"ps_attach\":{},\"rat\":\"{}\",\"mcc\":{},\"mnc\":{},\"operator\":\"{}\"}}",
                qmi::reg_state_name(n.reg_state),
                n.cs_attach,
                n.ps_attach,
                qmi::rat_name(n.primary_rat),
                n.mcc,
                n.mnc,
                status::json_escape(&n.operator),
            );
        }
        "signal" => {
            let s = qmi::parse_signal_info(&msg).unwrap_or_default();
            println!(
                "{{\"result\":{res},\"lte_rssi_dbm\":{},\"lte_rsrp_dbm\":{},\"lte_rsrq_db\":{},\"lte_snr_tenth_db\":{},\"nr5g_rsrp_dbm\":{},\"nr5g_rsrq_db\":{},\"nr5g_snr_tenth_db\":{}}}",
                s.lte_rssi_dbm.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.lte_rsrp_dbm.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.lte_rsrq_db.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.lte_snr_tenth_db.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.nr5g_rsrp_dbm.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.nr5g_rsrq_db.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
                s.nr5g_snr_tenth_db.map(|v| v.to_string()).unwrap_or_else(|| "null".to_string()),
            );
        }
        _ => return Err(format!("unknown decode kind '{kind}'")),
    }
    Ok(())
}

fn run() -> Result<(), String> {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 || args[1] == "-h" || args[1] == "--help" {
        usage();
        return Ok(());
    }
    match args[1].as_str() {
        "status" => {
            let mut file = DEFAULT_STATUS_FILE.to_string();
            let mut as_json = false;
            let mut i = 2;
            while i < args.len() {
                match args[i].as_str() {
                    "--json" => as_json = true,
                    "--status-file" if i + 1 < args.len() => {
                        i += 1;
                        file = args[i].clone();
                    }
                    other => return Err(format!("unexpected argument: {other}")),
                }
                i += 1;
            }
            let raw = fs::read(&file).map_err(|e| {
                if e.kind() == std::io::ErrorKind::PermissionDenied {
                    format!("failed to read {file}: {e} (check permissions or update cellulard)")
                } else {
                    format!("failed to read {file}: {e}")
                }
            })?;
            let content = String::from_utf8_lossy(&raw).into_owned();
            if as_json {
                print!("{content}");
            } else {
                let parsed = status::parse_flat_json(&content)?;
                status::print_human_status(&parsed);
            }
            Ok(())
        }
        "query" => {
            let mut as_json = false;
            let mut timeout_ms = 2000u64;
            let mut i = 2;
            while i < args.len() {
                match args[i].as_str() {
                    "--json" => as_json = true,
                    "--timeout-ms" if i + 1 < args.len() => {
                        i += 1;
                        timeout_ms = args[i]
                            .parse::<u64>()
                            .map_err(|e| format!("invalid --timeout-ms: {e}"))?;
                    }
                    other => return Err(format!("unexpected argument: {other}")),
                }
                i += 1;
            }
            iokit::run_query(as_json, timeout_ms)
        }
        "decode-qmi" => {
            if args.len() != 4 {
                return Err("usage: cellctl decode-qmi <rev|msisdn|ids|uim|nas|signal> <hex>".to_string());
            }
            decode_qmi_cmd(&args[2], &args[3])
        }
        other => Err(format!("unknown subcommand: {other}")),
    }
}

fn main() {
    if let Err(e) = run() {
        eprintln!("cellctl: error: {e}");
        process::exit(1);
    }
}
