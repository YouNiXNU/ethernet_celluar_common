// SPDX-License-Identifier: AGPL-3.0-only
#![allow(dead_code)]
//! Pure-Rust QMI wire TLV codec matching drivers/Cellular/CellularQmi.{h,c}.

pub const SVC_DMS: u32 = 0x02;
pub const SVC_NAS: u32 = 0x03;
pub const SVC_UIM: u32 = 0x0b;

pub const FLAG_REQUEST: u8 = 0x00;
pub const FLAG_RESPONSE: u8 = 0x02;

pub const DMS_GET_REVISION: u16 = 0x0023;
pub const DMS_GET_MSISDN: u16 = 0x0024;
pub const DMS_GET_IDS: u16 = 0x0025;
pub const DMS_GET_OPER_MODE: u16 = 0x002d;

pub const NAS_GET_SERV_SYS: u16 = 0x0024;
pub const NAS_GET_SIG_INFO: u16 = 0x004f;

pub const UIM_GET_CARD_STAT: u16 = 0x002f;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct QmiMsg<'a> {
    pub msg_type: u8,
    pub txn: u16,
    pub msg_id: u16,
    pub tlvs: &'a [u8],
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct DeviceIds {
    pub esn: String,
    pub imei: String,
    pub meid: String,
    pub imeisv: String,
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct UimCardInfo {
    pub num_cards: u8,
    pub first_card_state: u8,
    pub first_card_error: u8,
    pub has_present_app: bool,
    pub first_app_state: u8,
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct NasServingInfo {
    pub reg_state: u8,
    pub cs_attach: u8,
    pub ps_attach: u8,
    pub selected_net: u8,
    pub primary_rat: u8,
    pub mcc: u16,
    pub mnc: u16,
    pub operator: String,
}

#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct SignalInfo {
    pub gsm_rssi_dbm: Option<i8>,
    pub wcdma_rssi_dbm: Option<i8>,
    pub wcdma_ecio_half_db: Option<i16>,
    pub lte_rssi_dbm: Option<i8>,
    pub lte_rsrq_db: Option<i8>,
    pub lte_rsrp_dbm: Option<i16>,
    pub lte_snr_tenth_db: Option<i16>,
    pub nr5g_rsrp_dbm: Option<i16>,
    pub nr5g_snr_tenth_db: Option<i16>,
    pub nr5g_rsrq_db: Option<i16>,
}

fn rd_le16(p: &[u8]) -> u16 {
    u16::from_le_bytes([p[0], p[1]])
}

pub fn build_empty_req(txn: u16, msg_id: u16) -> [u8; 7] {
    let mut b = [0u8; 7];
    b[0] = FLAG_REQUEST;
    b[1..3].copy_from_slice(&txn.to_le_bytes());
    b[3..5].copy_from_slice(&msg_id.to_le_bytes());
    b
}

pub fn parse_msg(buf: &[u8]) -> Option<QmiMsg<'_>> {
    if buf.len() < 7 {
        return None;
    }
    let tlv_len = rd_le16(&buf[5..7]) as usize;
    if tlv_len != buf.len() - 7 {
        return None;
    }
    let tlvs = &buf[7..];
    let mut off = 0usize;
    while off < tlv_len {
        if tlv_len - off < 3 {
            return None;
        }
        let item_len = rd_le16(&tlvs[off + 1..off + 3]) as usize;
        if item_len > tlv_len - off - 3 {
            return None;
        }
        off += 3 + item_len;
    }
    Some(QmiMsg {
        msg_type: buf[0],
        txn: rd_le16(&buf[1..3]),
        msg_id: rd_le16(&buf[3..5]),
        tlvs,
    })
}

pub fn find_tlv<'a>(msg: &'a QmiMsg<'a>, tag: u8) -> Option<&'a [u8]> {
    let mut off = 0usize;
    while off + 3 <= msg.tlvs.len() {
        let t = msg.tlvs[off];
        let l = rd_le16(&msg.tlvs[off + 1..off + 3]) as usize;
        if l > msg.tlvs.len() - off - 3 {
            return None;
        }
        if t == tag {
            return Some(&msg.tlvs[off + 3..off + 3 + l]);
        }
        off += 3 + l;
    }
    None
}

pub fn result_code(msg: &QmiMsg<'_>) -> Option<u16> {
    let r = find_tlv(msg, 0x02)?;
    if r.len() != 4 {
        return None;
    }
    if rd_le16(&r[0..2]) == 0 {
        Some(0)
    } else {
        Some(rd_le16(&r[2..4]))
    }
}

fn read_ascii(src: &[u8]) -> String {
    let mut s = String::new();
    for &b in src {
        if b == 0 {
            break;
        }
        if (32..127).contains(&b) {
            s.push(b as char);
        }
    }
    s
}

pub fn parse_ascii_tlv01(msg: &QmiMsg<'_>) -> Option<String> {
    let v = find_tlv(msg, 0x01)?;
    let s = read_ascii(v);
    if s.is_empty() { None } else { Some(s) }
}

pub fn parse_device_ids(msg: &QmiMsg<'_>) -> Option<DeviceIds> {
    let mut ids = DeviceIds::default();
    if let Some(v) = find_tlv(msg, 0x10) { ids.esn = read_ascii(v); }
    if let Some(v) = find_tlv(msg, 0x11) { ids.imei = read_ascii(v); }
    if let Some(v) = find_tlv(msg, 0x12) { ids.meid = read_ascii(v); }
    if let Some(v) = find_tlv(msg, 0x13) { ids.imeisv = read_ascii(v); }
    if ids.esn.is_empty() && ids.imei.is_empty() && ids.meid.is_empty() && ids.imeisv.is_empty() {
        None
    } else {
        Some(ids)
    }
}

pub fn parse_uim_cards(msg: &QmiMsg<'_>) -> Option<UimCardInfo> {
    let v = find_tlv(msg, 0x10)?;
    if v.len() < 9 {
        return None;
    }
    let mut info = UimCardInfo {
        num_cards: v[8],
        ..Default::default()
    };
    if info.num_cards == 0 {
        return Some(info);
    }
    if v.len() < 15 {
        return None;
    }
    info.first_card_state = v[9];
    info.first_card_error = v[13];
    if v[14] > 0 && v.len() >= 18 {
        info.has_present_app = true;
        info.first_app_state = v[16];
    }
    Some(info)
}

pub fn parse_nas_serving(msg: &QmiMsg<'_>) -> Option<NasServingInfo> {
    let v = find_tlv(msg, 0x01)?;
    if v.len() < 5 {
        return None;
    }
    let mut out = NasServingInfo {
        reg_state: v[0],
        cs_attach: v[1],
        ps_attach: v[2],
        selected_net: v[3],
        primary_rat: if v[4] > 0 && v.len() >= 6 { v[5] } else { 0 },
        ..Default::default()
    };
    if let Some(p) = find_tlv(msg, 0x12) {
        if p.len() >= 5 {
            out.mcc = rd_le16(&p[0..2]);
            out.mnc = rd_le16(&p[2..4]);
            let dlen = p[4] as usize;
            let avail = p.len() - 5;
            out.operator = read_ascii(&p[5..5 + dlen.min(avail)]);
        }
    }
    Some(out)
}

pub fn parse_signal_info(msg: &QmiMsg<'_>) -> Option<SignalInfo> {
    let mut sig = SignalInfo::default();
    let mut any = false;
    if let Some(v) = find_tlv(msg, 0x10) {
        if !v.is_empty() {
            sig.gsm_rssi_dbm = Some(v[0] as i8);
            any = true;
        }
    }
    if let Some(v) = find_tlv(msg, 0x12) {
        if v.len() >= 3 {
            sig.wcdma_rssi_dbm = Some(v[0] as i8);
            sig.wcdma_ecio_half_db = Some(i16::from_le_bytes([v[1], v[2]]));
            any = true;
        }
    }
    if let Some(v) = find_tlv(msg, 0x14) {
        if v.len() >= 6 {
            sig.lte_rssi_dbm = Some(v[0] as i8);
            sig.lte_rsrq_db = Some(v[1] as i8);
            sig.lte_rsrp_dbm = Some(i16::from_le_bytes([v[2], v[3]]));
            sig.lte_snr_tenth_db = Some(i16::from_le_bytes([v[4], v[5]]));
            any = true;
        }
    }
    if let Some(v) = find_tlv(msg, 0x17) {
        if v.len() >= 4 {
            let rsrp = i16::from_le_bytes([v[0], v[1]]);
            let snr = i16::from_le_bytes([v[2], v[3]]);
            if rsrp != i16::MIN {
                sig.nr5g_rsrp_dbm = Some(rsrp);
                any = true;
            }
            if snr != i16::MIN {
                sig.nr5g_snr_tenth_db = Some(snr);
                any = true;
            }
        }
    }
    if let Some(v) = find_tlv(msg, 0x18) {
        if v.len() >= 2 {
            let rsrq = i16::from_le_bytes([v[0], v[1]]);
            if rsrq != i16::MIN {
                sig.nr5g_rsrq_db = Some(rsrq);
                any = true;
            }
        }
    }
    if any { Some(sig) } else { None }
}

pub fn rat_name(rat: u8) -> &'static str {
    match rat {
        0 => "none",
        1 => "CDMA2000 1x",
        2 => "CDMA2000 HRPD",
        3 => "AMPS",
        4 => "GSM",
        5 => "UMTS",
        8 => "LTE",
        9 => "TD-SCDMA",
        12 => "NR5G",
        _ => "unknown",
    }
}

pub fn sim_state_name(state: u8) -> &'static str {
    match state {
        0 => "absent",
        1 => "present",
        2 => "error",
        _ => "unknown",
    }
}

pub fn reg_state_name(state: u8) -> &'static str {
    match state {
        0 => "not-registered",
        1 => "registered",
        2 => "searching",
        3 => "denied",
        4 => "unknown",
        _ => "unknown",
    }
}

pub fn parse_hex(input: &str) -> Result<Vec<u8>, String> {
    let clean: String = input.chars().filter(|c| !c.is_whitespace() && *c != ':').collect();
    if clean.len() % 2 != 0 {
        return Err("hex string length must be even".to_string());
    }
    let mut out = Vec::with_capacity(clean.len() / 2);
    let bytes = clean.as_bytes();
    for i in (0..bytes.len()).step_by(2) {
        let s = std::str::from_utf8(&bytes[i..i + 2]).map_err(|e| e.to_string())?;
        let v = u8::from_str_radix(s, 16).map_err(|e| format!("invalid hex '{s}': {e}"))?;
        out.push(v);
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk_resp(txn: u16, msg_id: u16, tlvs: &[(u8, &[u8])]) -> Vec<u8> {
        let mut out = vec![FLAG_RESPONSE];
        out.extend_from_slice(&txn.to_le_bytes());
        out.extend_from_slice(&msg_id.to_le_bytes());
        out.extend_from_slice(&[0, 0]);
        for (tag, val) in tlvs {
            out.push(*tag);
            out.extend_from_slice(&(val.len() as u16).to_le_bytes());
            out.extend_from_slice(val);
        }
        let len = (out.len() - 7) as u16;
        out[5..7].copy_from_slice(&len.to_le_bytes());
        out
    }

    #[test]
    fn reject_truncated_tlv() {
        let bad = [FLAG_RESPONSE, 1, 0, 0x25, 0, 5, 0, 2, 99, 0, 0, 0];
        assert!(parse_msg(&bad).is_none());
    }

    #[test]
    fn decode_ids_msisdn_revision() {
        let rev_pkt = mk_resp(1, DMS_GET_REVISION, &[(2, &[0, 0, 0, 0]), (1, b"MPSS.TEST.1")]);
        let rev_msg = parse_msg(&rev_pkt).unwrap();
        assert_eq!(result_code(&rev_msg), Some(0));
        assert_eq!(parse_ascii_tlv01(&rev_msg).as_deref(), Some("MPSS.TEST.1"));

        let num_pkt = mk_resp(2, DMS_GET_MSISDN, &[(2, &[0, 0, 0, 0]), (1, b"+8613800138000")]);
        let num_msg = parse_msg(&num_pkt).unwrap();
        assert_eq!(parse_ascii_tlv01(&num_msg).as_deref(), Some("+8613800138000"));

        let ids_pkt = mk_resp(
            3,
            DMS_GET_IDS,
            &[(2, &[0, 0, 0, 0]), (0x11, b"000000000000000"), (0x13, b"02"), (0x12, b"A0000000")],
        );
        let ids_msg = parse_msg(&ids_pkt).unwrap();
        let ids = parse_device_ids(&ids_msg).unwrap();
        assert_eq!(ids.imei, "000000000000000");
        assert_eq!(ids.imeisv, "02");
        assert_eq!(ids.meid, "A0000000");
    }

    #[test]
    fn decode_nas_and_signal_with_unavailable_sentinel() {
        let nas_pkt = mk_resp(
            4,
            NAS_GET_SERV_SYS,
            &[
                (2, &[0, 0, 0, 0]),
                (1, &[1, 1, 1, 2, 1, 12]),
                (0x12, &[0xcc, 0x01, 0x0b, 0x00, 4, b'T', b'E', b'S', b'T']),
            ],
        );
        let nas = parse_nas_serving(&parse_msg(&nas_pkt).unwrap()).unwrap();
        assert_eq!(nas.reg_state, 1);
        assert_eq!(nas.primary_rat, 12);
        assert_eq!(nas.mcc, 460);
        assert_eq!(nas.mnc, 11);
        assert_eq!(nas.operator, "TEST");

        let mut lte = [0u8; 6];
        lte[0] = (-67i8) as u8;
        lte[1] = (-14i8) as u8;
        lte[2..4].copy_from_slice(&(-103i16).to_le_bytes());
        lte[4..6].copy_from_slice(&(64i16).to_le_bytes());
        let mut nr = [0u8; 4];
        nr[0..2].copy_from_slice(&(-94i16).to_le_bytes());
        nr[2..4].copy_from_slice(&i16::MIN.to_le_bytes()); // unavailable
        let sig_pkt = mk_resp(5, NAS_GET_SIG_INFO, &[(2, &[0, 0, 0, 0]), (0x14, &lte), (0x17, &nr)]);
        let sig = parse_signal_info(&parse_msg(&sig_pkt).unwrap()).unwrap();
        assert_eq!(sig.lte_rssi_dbm, Some(-67));
        assert_eq!(sig.lte_rsrp_dbm, Some(-103));
        assert_eq!(sig.lte_snr_tenth_db, Some(64));
        assert_eq!(sig.nr5g_rsrp_dbm, Some(-94));
        assert_eq!(sig.nr5g_snr_tenth_db, None);
    }
}
