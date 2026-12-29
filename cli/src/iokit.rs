// SPDX-License-Identifier: AGPL-3.0-only
//! Direct macOS IOKit client for CellularModemControl (used by `cellctl query`).

#[cfg(target_os = "macos")]
mod mac {
    use crate::qmi::{self, DeviceIds, NasServingInfo, SignalInfo, UimCardInfo};
    use std::ffi::{CStr, CString};
    use std::os::raw::{c_char, c_void};
    use std::ptr;
    use std::thread;
    use std::time::{Duration, Instant};

    const SERVICE_NAME: &str = "CellularModemControl";
    const QRTR_MAX_PACKET: usize = 4096;
    const QRTR_MAX_SERVICES: usize = 64;

    const SEL_GET_STATUS: u32 = 0;
    const SEL_QRTR_REGISTER: u32 = 1;
    const SEL_QRTR_SEND: u32 = 2;
    const SEL_QRTR_POLL: u32 = 3;
    const SEL_QRTR_LOOKUP: u32 = 4;

    const EV_PACKET: u32 = 1;

    const PORT_UIM: u32 = 0x4011;
    const PORT_DMS: u32 = 0x4012;
    const PORT_NAS: u32 = 0x4013;

    type MachPort = u32;
    type KernReturn = i32;

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct CellularStatusSnapshot {
        abi_version: u32,
        modem_powered: u32,
        modem_ready: u32,
        qrtr_up: u32,
        qrtr_services: u32,
        qrtr_rx: u32,
        qrtr_tx: u32,
        wan_ready: u32,
        data_port_status: i32,
        ep_type: u32,
        wan_tx_ep: u32,
        wan_rx_ep: u32,
        default_mux_id: u32,
        max_mtu: u32,
        eth_link_up: u32,
        eth_mtu: u32,
        prefer_wifi_primary: u32,
        reserved0: u32,
        wan_tx_packets: u64,
        wan_rx_packets: u64,
        wan_dropped: u64,
        eth_tx_packets: u64,
        eth_rx_packets: u64,
        eth_arp_replies: u64,
        eth_nd_replies: u64,
        ipv4_addr: u32,
        ipv4_mask: u32,
        ipv4_gw: u32,
        has_ipv6: u32,
        ipv6_gw: [u8; 16],
        ifname: [u8; 16],
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    struct QrtrService {
        service: u32,
        instance: u32,
        node: u32,
        port: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct QrtrServiceList {
        count: u32,
        total_available: u32,
        entries: [QrtrService; QRTR_MAX_SERVICES],
    }

    #[repr(C)]
    struct QrtrSendReq {
        local_port: u32,
        dst_node: u32,
        dst_port: u32,
        length: u32,
        data: [u8; QRTR_MAX_PACKET],
    }

    #[repr(C)]
    struct QrtrEvent {
        kind: u32,
        local_port: u32,
        node: u32,
        port: u32,
        service: u32,
        instance: u32,
        length: u32,
        dropped: u32,
        data: [u8; QRTR_MAX_PACKET],
    }

    #[link(name = "IOKit", kind = "framework")]
    extern "C" {
        static kIOMainPortDefault: MachPort;
        static mach_task_self_: MachPort;
        fn IOServiceMatching(name: *const c_char) -> *mut c_void;
        fn IOServiceGetMatchingService(main_port: MachPort, matching: *mut c_void) -> u32;
        fn IOServiceOpen(service: u32, owning_task: MachPort, conn_type: u32, connect: *mut u32) -> KernReturn;
        fn IOServiceClose(connect: u32) -> KernReturn;
        fn IOObjectRelease(object: u32) -> KernReturn;
        fn IOConnectCallScalarMethod(
            connect: u32,
            selector: u32,
            input: *const u64,
            input_cnt: u32,
            output: *mut u64,
            output_cnt: *mut u32,
        ) -> KernReturn;
        fn IOConnectCallStructMethod(
            connect: u32,
            selector: u32,
            input_struct: *const c_void,
            input_size: usize,
            output_struct: *mut c_void,
            output_size: *mut usize,
        ) -> KernReturn;
    }

    struct Client(u32);
    impl Drop for Client {
        fn drop(&mut self) {
            unsafe { let _ = IOServiceClose(self.0); }
        }
    }

    impl Client {
        fn open() -> Result<Self, String> {
            let cname = CString::new(SERVICE_NAME).unwrap();
            unsafe {
                let matching = IOServiceMatching(cname.as_ptr());
                if matching.is_null() {
                    return Err("IOServiceMatching returned null".to_string());
                }
                let svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
                if svc == 0 {
                    return Err(format!("{SERVICE_NAME} service not found"));
                }
                let mut conn = 0u32;
                let kr = IOServiceOpen(svc, mach_task_self_, 0, &mut conn);
                IOObjectRelease(svc);
                if kr != 0 {
                    return Err(format!("IOServiceOpen failed ({kr:#x}); is cellulard holding the exclusive client?"));
                }
                Ok(Self(conn))
            }
        }

        fn get_status(&self) -> Result<CellularStatusSnapshot, String> {
            let mut snap: CellularStatusSnapshot = unsafe { std::mem::zeroed() };
            let mut sz = std::mem::size_of::<CellularStatusSnapshot>();
            let kr = unsafe {
                IOConnectCallStructMethod(
                    self.0, SEL_GET_STATUS, ptr::null(), 0,
                    (&mut snap as *mut CellularStatusSnapshot).cast(), &mut sz,
                )
            };
            if kr != 0 {
                return Err(format!("kCellularSelGetStatus failed ({kr:#x})"));
            }
            Ok(snap)
        }

        fn qrtr_lookup(&self) -> Result<Vec<QrtrService>, String> {
            let mut list: QrtrServiceList = unsafe { std::mem::zeroed() };
            let mut sz = std::mem::size_of::<QrtrServiceList>();
            let kr = unsafe {
                IOConnectCallStructMethod(
                    self.0, SEL_QRTR_LOOKUP, ptr::null(), 0,
                    (&mut list as *mut QrtrServiceList).cast(), &mut sz,
                )
            };
            if kr != 0 {
                return Err(format!("kCellularSelQrtrLookup failed ({kr:#x})"));
            }
            let n = (list.count as usize).min(QRTR_MAX_SERVICES);
            Ok(list.entries[..n].to_vec())
        }

        fn qrtr_register(&self, local_port: u32, svc: QrtrService) -> Result<(), String> {
            let input = [local_port as u64, svc.service as u64, svc.instance as u64];
            let kr = unsafe {
                IOConnectCallScalarMethod(self.0, SEL_QRTR_REGISTER, input.as_ptr(), 3, ptr::null_mut(), ptr::null_mut())
            };
            if kr != 0 {
                return Err(format!("kCellularSelQrtrRegister failed ({kr:#x})"));
            }
            Ok(())
        }

        fn qrtr_send_wait(&self, local_port: u32, svc: QrtrService, txn: u16, msg_id: u16, timeout: Duration) -> Result<Vec<u8>, String> {
            let payload = qmi::build_empty_req(txn, msg_id);
            let mut req: QrtrSendReq = unsafe { std::mem::zeroed() };
            req.local_port = local_port;
            req.dst_node = svc.node;
            req.dst_port = svc.port;
            req.length = payload.len() as u32;
            req.data[..payload.len()].copy_from_slice(&payload);
            let kr = unsafe {
                IOConnectCallStructMethod(
                    self.0, SEL_QRTR_SEND,
                    (&req as *const QrtrSendReq).cast(), std::mem::size_of::<QrtrSendReq>(),
                    ptr::null_mut(), ptr::null_mut(),
                )
            };
            if kr != 0 {
                return Err(format!("kCellularSelQrtrSend({msg_id:#x}) failed ({kr:#x})"));
            }
            let deadline = Instant::now() + timeout;
            while Instant::now() < deadline {
                let mut ev: QrtrEvent = unsafe { std::mem::zeroed() };
                let mut sz = std::mem::size_of::<QrtrEvent>();
                let pkr = unsafe {
                    IOConnectCallStructMethod(
                        self.0, SEL_QRTR_POLL, ptr::null(), 0,
                        (&mut ev as *mut QrtrEvent).cast(), &mut sz,
                    )
                };
                if pkr == 0 && ev.kind == EV_PACKET && ev.local_port == local_port {
                    let len = (ev.length as usize).min(QRTR_MAX_PACKET);
                    let raw = ev.data[..len].to_vec();
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if m.msg_type == qmi::FLAG_RESPONSE && m.txn == txn && m.msg_id == msg_id {
                            return Ok(raw);
                        }
                    }
                }
                thread::sleep(Duration::from_millis(20));
            }
            Err(format!("timeout waiting for QMI response {msg_id:#x}"))
        }
    }

    fn find_service(list: &[QrtrService], id: u32) -> Option<QrtrService> {
        list.iter()
            .copied()
            .filter(|s| s.service == id)
            .min_by_key(|s| s.instance >> 8)
    }

    pub fn run_query(as_json: bool, timeout_ms: u64) -> Result<(), String> {
        let client = Client::open()?;
        let snap = client.get_status()?;
        let ifname = unsafe {
            let end = snap.ifname.iter().position(|&b| b == 0).unwrap_or(snap.ifname.len());
            CStr::from_bytes_with_nul(&[&snap.ifname[..end], &[0]].concat())
                .ok()
                .and_then(|c| c.to_str().ok())
                .unwrap_or("")
                .to_string()
        };
        let timeout = Duration::from_millis(timeout_ms);
        let mut revision = String::new();
        let mut msisdn = String::new();
        let mut ids = DeviceIds::default();
        let mut uim = UimCardInfo::default();
        let mut nas = NasServingInfo::default();
        let mut sig = SignalInfo::default();

        if snap.modem_ready != 0 && snap.qrtr_up != 0 {
            let svcs = client.qrtr_lookup()?;
            let mut txn = 1u16;
            if let Some(dms) = find_service(&svcs, qmi::SVC_DMS) {
                let _ = client.qrtr_register(PORT_DMS, dms);
                if let Ok(raw) = client.qrtr_send_wait(PORT_DMS, dms, txn, qmi::DMS_GET_REVISION, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            revision = qmi::parse_ascii_tlv01(&m).unwrap_or_default();
                        }
                    }
                }
                txn += 1;
                if let Ok(raw) = client.qrtr_send_wait(PORT_DMS, dms, txn, qmi::DMS_GET_IDS, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            ids = qmi::parse_device_ids(&m).unwrap_or_default();
                        }
                    }
                }
                txn += 1;
                if let Ok(raw) = client.qrtr_send_wait(PORT_DMS, dms, txn, qmi::DMS_GET_MSISDN, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            msisdn = qmi::parse_ascii_tlv01(&m).unwrap_or_default();
                        }
                    }
                }
                txn += 1;
            }
            if let Some(u) = find_service(&svcs, qmi::SVC_UIM) {
                let _ = client.qrtr_register(PORT_UIM, u);
                if let Ok(raw) = client.qrtr_send_wait(PORT_UIM, u, txn, qmi::UIM_GET_CARD_STAT, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            uim = qmi::parse_uim_cards(&m).unwrap_or_default();
                        }
                    }
                }
                txn += 1;
            }
            if let Some(n) = find_service(&svcs, qmi::SVC_NAS) {
                let _ = client.qrtr_register(PORT_NAS, n);
                if let Ok(raw) = client.qrtr_send_wait(PORT_NAS, n, txn, qmi::NAS_GET_SERV_SYS, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            nas = qmi::parse_nas_serving(&m).unwrap_or_default();
                        }
                    }
                }
                txn += 1;
                if let Ok(raw) = client.qrtr_send_wait(PORT_NAS, n, txn, qmi::NAS_GET_SIG_INFO, timeout) {
                    if let Some(m) = qmi::parse_msg(&raw) {
                        if qmi::result_code(&m) == Some(0) {
                            sig = qmi::parse_signal_info(&m).unwrap_or_default();
                        }
                    }
                }
            }
        }

        let json = format!(
            "{{\n  \"phase\": \"{}\",\n  \"ifname\": \"{}\",\n  \"primary_rank\": \"{}\",\n  \"modem_powered\": {},\n  \"modem_ready\": {},\n  \"qrtr_up\": {},\n  \"qrtr_services\": {},\n  \"wan_ready\": {},\n  \"eth_link_up\": {},\n  \"eth_mtu\": {},\n  \"revision\": \"{}\",\n  \"imei\": \"{}\",\n  \"imeisv\": \"{}\",\n  \"meid\": \"{}\",\n  \"msisdn\": \"{}\",\n  \"sim_cards\": {},\n  \"sim_state\": {},\n  \"nas_reg_state\": {},\n  \"nas_ps_attach\": {},\n  \"nas_rat\": {},\n  \"mcc\": {},\n  \"mnc\": {},\n  \"operator\": \"{}\",\n  \"lte_rssi_dbm\": {},\n  \"lte_rsrp_dbm\": {},\n  \"lte_rsrq_db\": {},\n  \"lte_snr_tenth_db\": {},\n  \"has_lte_signal\": {},\n  \"nr5g_rsrp_dbm\": {},\n  \"nr5g_rsrq_db\": {},\n  \"nr5g_snr_tenth_db\": {},\n  \"has_nr5g_signal\": {}\n}}",
            if snap.eth_link_up != 0 { "connected" } else { "idle" },
            crate::status::json_escape(&ifname),
            if snap.prefer_wifi_primary != 0 { "Last" } else { "Default" },
            snap.modem_powered, snap.modem_ready, snap.qrtr_up, snap.qrtr_services,
            snap.wan_ready, snap.eth_link_up, snap.eth_mtu,
            crate::status::json_escape(&revision),
            crate::status::json_escape(&ids.imei),
            crate::status::json_escape(&ids.imeisv),
            crate::status::json_escape(&ids.meid),
            crate::status::json_escape(&msisdn),
            uim.num_cards, uim.first_card_state,
            nas.reg_state, nas.ps_attach, nas.primary_rat,
            nas.mcc, nas.mnc, crate::status::json_escape(&nas.operator),
            sig.lte_rssi_dbm.unwrap_or(0), sig.lte_rsrp_dbm.unwrap_or(0),
            sig.lte_rsrq_db.unwrap_or(0), sig.lte_snr_tenth_db.unwrap_or(0),
            sig.lte_rssi_dbm.is_some() || sig.lte_rsrp_dbm.is_some(),
            sig.nr5g_rsrp_dbm.unwrap_or(0), sig.nr5g_rsrq_db.unwrap_or(0),
            sig.nr5g_snr_tenth_db.unwrap_or(0),
            sig.nr5g_rsrp_dbm.is_some() || sig.nr5g_snr_tenth_db.is_some(),
        );
        if as_json {
            println!("{json}");
        } else {
            let parsed = crate::status::parse_flat_json(&json)?;
            crate::status::print_human_status(&parsed);
        }
        Ok(())
    }
}

#[cfg(target_os = "macos")]
pub use mac::run_query;

#[cfg(not(target_os = "macos"))]
pub fn run_query(_as_json: bool, _timeout_ms: u64) -> Result<(), String> {
    Err("direct IOKit query requires macOS; use `cellctl status --status-file <path>` or `cellctl decode-qmi` on this host".to_string())
}
