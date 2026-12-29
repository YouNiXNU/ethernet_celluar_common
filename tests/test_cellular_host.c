/* SPDX-License-Identifier: AGPL-3.0-only */
/* Host unit tests for generic CellularEthShim and CellularQmi (C11, ASan/UBSan). */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../kernel/CellularEthShim.h"
#include "../kernel/CellularModemAbi.h"
#include "../kernel/CellularQmi.h"

static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    wr_le16(p, (uint16_t)(v & 0xffffu));
    wr_le16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t ref_icmpv6_checksum(const uint8_t src[16], const uint8_t dst[16],
                                    const uint8_t *icmp, size_t len) {
    uint32_t sum = 0u;
    for (size_t i = 0; i < 16; i += 2) sum += rd_be16(src + i);
    for (size_t i = 0; i < 16; i += 2) sum += rd_be16(dst + i);
    sum += (uint32_t)len + 58u;
    for (size_t i = 0; i + 1 < len; i += 2) sum += rd_be16(icmp + i);
    if (len & 1u) sum += (uint32_t)icmp[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)(~sum & 0xffffu);
}

static uint32_t make_nbo_ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    uint8_t bytes[4] = {a, b, c, d};
    uint32_t v = 0;
    memcpy(&v, bytes, 4);
    return v;
}

static void test_mac_derivation(void) {
    uint8_t wifi_mac[6], cell_mac[6], gw_mac[6];
    const uint64_t seed = 0x1122334455667788ULL;
    /* Standard 64-bit FNV-1a locally-administered MAC check */
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < 8; ++i)
        h = (h ^ (uint8_t)(seed >> (8 * i))) * 0x100000001b3ULL;
    for (unsigned i = 0; i < 6; ++i) wifi_mac[i] = (uint8_t)(h >> (8 * i));
    wifi_mac[0] = (uint8_t)((wifi_mac[0] & 0xfe) | 0x02);

    cellular_eth_derive_mac(seed, 0x43454c4cu, cell_mac);
    cellular_eth_gateway_mac(gw_mac);
    assert((cell_mac[0] & 0x03u) == 0x02u); /* locally administered unicast */
    assert(memcmp(wifi_mac, cell_mac, 6) != 0);
    assert(memcmp(gw_mac, cell_mac, 6) != 0);
    assert((gw_mac[0] & 0x03u) == 0x02u);
}

static void test_eth_shim(void) {
    CellularEthConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cellular_eth_derive_mac(0xdeadbeefULL, 0x43454c4cu, cfg.host_mac);
    cellular_eth_gateway_mac(cfg.gw_mac);
    cfg.mtu = CELLULAR_MAX_MTU;
    cfg.link_up = false;
    cfg.has_ipv4 = true;
    cfg.ipv4_addr = make_nbo_ipv4(10, 12, 34, 56);
    cfg.ipv4_gw = make_nbo_ipv4(10, 12, 34, 1);
    cfg.has_ipv6 = true;
    uint8_t gw6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0, 0, 0, 1};
    memcpy(cfg.ipv6_gw, gw6, 16);

    uint8_t frame[1600];
    memset(frame, 0, sizeof(frame));
    CellularEthTxAction act;

    /* Link down -> ENETDOWN (never EPERM) */
    wr_be16(frame + 12, CELLULAR_ETH_TYPE_IPV4);
    frame[14] = 0x45;
    wr_be16(frame + 16, 20);
    cellular_eth_classify_tx(frame, 34, &cfg, &act);
    assert(act.kind == kCellularTxDrop && act.err == ENETDOWN && act.err != EPERM);

    cfg.link_up = true;

    /* Unknown EtherType -> EPROTONOSUPPORT */
    wr_be16(frame + 12, 0x88b5u);
    cellular_eth_classify_tx(frame, 60, &cfg, &act);
    assert(act.kind == kCellularTxDrop && act.err == EPROTONOSUPPORT && act.err != EPERM);

    /* Short/truncated frame -> EINVAL */
    cellular_eth_classify_tx(frame, 10, &cfg, &act);
    assert(act.kind == kCellularTxDrop && act.err == EINVAL);

    /* IPv4 normal forward (strips 14B Ethernet header) */
    memset(frame, 0, sizeof(frame));
    wr_be16(frame + 12, CELLULAR_ETH_TYPE_IPV4);
    frame[14] = 0x45;
    wr_be16(frame + 16, 60);
    cellular_eth_classify_tx(frame, 14 + 60, &cfg, &act);
    assert(act.kind == kCellularTxForwardIp && act.err == 0);
    assert(act.ip_version == 4u && act.ip_offset == 14u && act.ip_len == 60u);

    /* IPv4 oversized MTU > 1492 -> EMSGSIZE */
    wr_be16(frame + 16, 1493);
    cellular_eth_classify_tx(frame, 14 + 1493, &cfg, &act);
    assert(act.kind == kCellularTxDrop && act.err == EMSGSIZE);

    /* ARP Request for gateway -> synthetic ARP Reply */
    memset(frame, 0, sizeof(frame));
    memset(frame, 0xff, 6);
    memcpy(frame + 6, cfg.host_mac, 6);
    wr_be16(frame + 12, CELLULAR_ETH_TYPE_ARP);
    wr_be16(frame + 14, 1); /* HTYPE=Ethernet */
    wr_be16(frame + 16, 0x0800);
    frame[18] = 6; frame[19] = 4;
    wr_be16(frame + 20, 1); /* Request */
    memcpy(frame + 22, cfg.host_mac, 6);
    memcpy(frame + 28, &cfg.ipv4_addr, 4);
    memcpy(frame + 38, &cfg.ipv4_gw, 4);
    cellular_eth_classify_tx(frame, CELLULAR_ETH_ARP_LEN, &cfg, &act);
    assert(act.kind == kCellularTxLocalReply && act.is_nd_reply == 0u);
    assert(act.reply_len == CELLULAR_ETH_ARP_LEN);
    assert(memcmp(act.reply_buf, cfg.host_mac, 6) == 0);
    assert(memcmp(act.reply_buf + 6, cfg.gw_mac, 6) == 0);
    assert(rd_be16(act.reply_buf + 20) == 2u); /* Reply */
    assert(memcmp(act.reply_buf + 28, &cfg.ipv4_gw, 4) == 0);

    /* Unrelated ARP target -> dropped quietly with err == 0 */
    uint32_t other = make_nbo_ipv4(10, 99, 99, 99);
    memcpy(frame + 38, &other, 4);
    cellular_eth_classify_tx(frame, CELLULAR_ETH_ARP_LEN, &cfg, &act);
    assert(act.kind == kCellularTxDrop && act.err == 0);

    /* IPv6 ICMPv6 NS -> NA with valid RFC 8200 checksum */
    memset(frame, 0, sizeof(frame));
    memcpy(frame + 6, cfg.host_mac, 6);
    wr_be16(frame + 12, CELLULAR_ETH_TYPE_IPV6);
    frame[14] = 0x60;
    wr_be16(frame + 18, 24); /* payload len */
    frame[20] = 58;          /* ICMPv6 */
    frame[21] = 255;
    uint8_t src6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x11, 0x22, 0x33, 0, 0, 0, 2};
    memcpy(frame + 22, src6, 16);
    memcpy(frame + 38, gw6, 16);
    frame[54] = 135; /* NS */
    frame[55] = 0;
    memcpy(frame + 62, gw6, 16);
    cellular_eth_classify_tx(frame, 14 + 40 + 24, &cfg, &act);
    assert(act.kind == kCellularTxLocalReply && act.is_nd_reply == 1u);
    assert(act.reply_len == CELLULAR_ETH_NA_LEN);
    assert(act.reply_buf[54] == 136u); /* NA */
    assert(act.reply_buf[21] == 255u); /* Hop limit 255 */
    assert(memcmp(act.reply_buf + 80, cfg.gw_mac, 6) == 0);
    /* Independent checksum verification: sum over pseudo-header + NA must yield 0! */
    assert(ref_icmpv6_checksum(act.reply_buf + 22, act.reply_buf + 38,
                               act.reply_buf + 54, 32u) == 0u);

    /* IPv6 RX wrap + overflow rejection */
    uint8_t rx_ip6[48];
    memset(rx_ip6, 0, sizeof(rx_ip6));
    rx_ip6[0] = 0x60;
    uint8_t wrapped[128];
    size_t wn = cellular_eth_wrap_rx(rx_ip6, sizeof(rx_ip6), cfg.host_mac, cfg.gw_mac,
                                     wrapped, sizeof(wrapped));
    assert(wn == 14 + sizeof(rx_ip6));
    assert(rd_be16(wrapped + 12) == CELLULAR_ETH_TYPE_IPV6);
    assert(cellular_eth_wrap_rx(rx_ip6, sizeof(rx_ip6), cfg.host_mac, cfg.gw_mac,
                                wrapped, 20) == 0u);
}

static size_t append_tlv(uint8_t *buf, size_t at, uint8_t tag, const void *val, uint16_t len) {
    buf[at] = tag;
    wr_le16(buf + at + 1, len);
    if (len) memcpy(buf + at + 3, val, len);
    return at + 3 + len;
}

static void finish_resp(uint8_t *buf, uint16_t txn, uint16_t msg_id, size_t end) {
    buf[0] = CELLULAR_QMI_FLAG_RESPONSE;
    wr_le16(buf + 1, txn);
    wr_le16(buf + 3, msg_id);
    wr_le16(buf + 5, (uint16_t)(end - 7));
}

static void test_qmi_codec(void) {
    uint8_t buf[256];
    CellularQmiMsg msg;

    /* Malformed/truncated TLV framing must fail */
    buf[0] = 2; wr_le16(buf + 1, 1); wr_le16(buf + 3, 0x2d); wr_le16(buf + 5, 5);
    buf[7] = 0x02; wr_le16(buf + 8, 99); buf[10] = 0; buf[11] = 0;
    assert(!cellular_qmi_parse(buf, 12, &msg));

    /* UIM GetCardStatus */
    uint8_t res_ok[4] = {0, 0, 0, 0};
    uint8_t res_52[4] = {1, 0, 52, 0};
    uint8_t cards[29];
    memset(cards, 0, sizeof(cards));
    cards[8] = 1;  /* num_cards */
    cards[9] = 1;  /* card_state = PRESENT */
    cards[13] = 0; /* error_code */
    cards[14] = 1; /* num_apps */
    cards[15] = 2; /* USIM */
    cards[16] = 7; /* READY */
    size_t n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x10, cards, sizeof(cards));
    finish_resp(buf, 7, CELLULAR_QMI_UIM_GET_CARD_STAT, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    assert(cellular_qmi_result(&msg) == 0u);
    CellularUimCardInfo uim;
    assert(cellular_qmi_parse_uim_cards(&msg, &uim));
    assert(uim.num_cards == 1 && uim.first_card_state == 1 && uim.has_present_app && uim.first_app_state == 7);

    /* DMS SetOperatingMode error=52 */
    n = cellular_qmi_build_dms_set_mode(buf, sizeof(buf), 9, 0);
    assert(n == 11 && buf[3] == 0x2e && buf[10] == 0);
    n = append_tlv(buf, 7, 0x02, res_52, 4);
    finish_resp(buf, 9, CELLULAR_QMI_DMS_SET_OPER_MODE, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    assert(cellular_qmi_result(&msg) == CELLULAR_QMI_DMS_ERR_NOT_READY);

    /* NAS GetServingSystem */
    uint8_t nas_v[6] = {1, 1, 1, 2, 1, 8}; /* registered, CS+PS attached, LTE */
    uint8_t plmn[9] = {0xcc, 0x01, 0x0b, 0x00, 4, 'T', 'E', 'S', 'T'};
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x01, nas_v, sizeof(nas_v));
    n = append_tlv(buf, n, 0x12, plmn, sizeof(plmn));
    finish_resp(buf, 11, CELLULAR_QMI_NAS_GET_SERV_SYS, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    CellularNasServingInfo nas;
    assert(cellular_qmi_parse_nas_serving(&msg, &nas));
    assert(nas.reg_state == 1 && nas.ps_attach == 1 && nas.primary_rat == 8);
    assert(nas.mcc == 460 && nas.mnc == 11 && strcmp(nas.desc, "TEST") == 0);

    /* WDS BindMux / StartNet / StopNet builders */
    n = cellular_qmi_build_wds_bind_mux(buf, sizeof(buf), 12, 2u, 2u, 1u);
    assert(n > 7 && buf[3] == 0xa2);
    n = cellular_qmi_build_wds_set_ip_family(buf, sizeof(buf), 13, 4u);
    assert(n == 11 && buf[3] == 0x4d && buf[10] == 4u);
    n = cellular_qmi_build_wds_start_net(buf, sizeof(buf), 14, "internet", 4u);
    assert(n > 7 && buf[3] == 0x20);
    n = cellular_qmi_build_wds_stop_net(buf, sizeof(buf), 15, 0x12345678u);
    assert(n == 14 && buf[3] == 0x21);

    /* WDS GetCurrentSettings (IPv4 + IPv6 + DNS + MTU) */
    uint8_t ip4[4], mask4[4], gw4[4], dns4[4], mtu_le[4], ip6[17], gw6[16];
    wr_le32(ip4, 0x0a0c2238u);   /* 10.12.34.56 in QMI LE */
    wr_le32(mask4, 0xffffff00u); /* 255.255.255.0 */
    wr_le32(gw4, 0x0a0c2201u);   /* 10.12.34.1 */
    wr_le32(dns4, 0x08080808u);  /* 8.8.8.8 */
    wr_le32(mtu_le, 1420u);
    memset(ip6, 0, sizeof(ip6));
    ip6[0] = 0x24; ip6[1] = 0x08; ip6[15] = 0x02; ip6[16] = 64;
    memset(gw6, 0, sizeof(gw6));
    gw6[0] = 0xfe; gw6[1] = 0x80; gw6[15] = 0x01;
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x1e, ip4, 4);
    n = append_tlv(buf, n, 0x21, mask4, 4);
    n = append_tlv(buf, n, 0x20, gw4, 4);
    n = append_tlv(buf, n, 0x15, dns4, 4);
    n = append_tlv(buf, n, 0x25, ip6, 17);
    n = append_tlv(buf, n, 0x26, gw6, 16);
    n = append_tlv(buf, n, 0x29, mtu_le, 4);
    finish_resp(buf, 16, CELLULAR_QMI_WDS_GET_SETTINGS, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    CellularWdsSettings wds;
    assert(cellular_qmi_parse_wds_settings(&msg, &wds));
    assert(wds.has_ipv4 && wds.ipv4_addr == make_nbo_ipv4(10, 12, 34, 56));
    assert(wds.ipv4_mask == make_nbo_ipv4(255, 255, 255, 0));
    assert(wds.ipv4_gw == make_nbo_ipv4(10, 12, 34, 1));
    assert(wds.ipv4_dns1 == make_nbo_ipv4(8, 8, 8, 8));
    assert(wds.has_ipv6 && wds.ipv6_prefix_len == 64 && wds.ipv6_addr[0] == 0x24);
    assert(wds.ipv6_gw[0] == 0xfe && wds.ipv6_gw[1] == 0x80);
    assert(wds.mtu == 1420u);

    /* DMS GetRevision (0x23) */
    const char *rev_in = "MPSS.HI.4.3.c2-TEST";
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x01, rev_in, (uint16_t)strlen(rev_in));
    finish_resp(buf, 17, CELLULAR_QMI_DMS_GET_REVISION, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    char rev[64];
    assert(cellular_qmi_parse_dms_revision(&msg, rev, sizeof(rev)));
    assert(strcmp(rev, rev_in) == 0);

    /* DMS GetMsisdn (0x24) */
    const char *num_in = "+8613800138000";
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x01, num_in, (uint16_t)strlen(num_in));
    finish_resp(buf, 18, CELLULAR_QMI_DMS_GET_MSISDN, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    char msisdn[32];
    assert(cellular_qmi_parse_dms_msisdn(&msg, msisdn, sizeof(msisdn)));
    assert(strcmp(msisdn, num_in) == 0);

    /* DMS GetIds (0x25) */
    const char *imei_in = "000000000000000";
    const char *imeisv_in = "01";
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x11, imei_in, (uint16_t)strlen(imei_in));
    n = append_tlv(buf, n, 0x13, imeisv_in, (uint16_t)strlen(imeisv_in));
    finish_resp(buf, 19, CELLULAR_QMI_DMS_GET_IDS, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    CellularDeviceIds ids;
    assert(cellular_qmi_parse_dms_ids(&msg, &ids));
    assert(strcmp(ids.imei, imei_in) == 0 && strcmp(ids.imeisv, imeisv_in) == 0);

    /* NAS GetSignalInfo (0x4f): LTE + NR5G */
    uint8_t lte_sig[6] = { (uint8_t)-67, (uint8_t)-14, 0, 0, 0, 0 };
    wr_le16(lte_sig + 2, (uint16_t)(int16_t)-103);
    wr_le16(lte_sig + 4, (uint16_t)(int16_t)64);
    uint8_t nr_sig[4];
    wr_le16(nr_sig, (uint16_t)(int16_t)-94);
    wr_le16(nr_sig + 2, (uint16_t)(int16_t)150);
    uint8_t nr_rsrq[2];
    wr_le16(nr_rsrq, (uint16_t)(int16_t)-11);
    n = append_tlv(buf, 7, 0x02, res_ok, 4);
    n = append_tlv(buf, n, 0x14, lte_sig, sizeof(lte_sig));
    n = append_tlv(buf, n, 0x17, nr_sig, sizeof(nr_sig));
    n = append_tlv(buf, n, 0x18, nr_rsrq, sizeof(nr_rsrq));
    finish_resp(buf, 20, CELLULAR_QMI_NAS_GET_SIG_INFO, n);
    assert(cellular_qmi_parse(buf, n, &msg));
    CellularSignalInfo sig;
    assert(cellular_qmi_parse_nas_signal_info(&msg, &sig));
    assert(sig.has_lte && sig.lte_rssi_dbm == -67 && sig.lte_rsrq_db == -14 && sig.lte_rsrp_dbm == -103 && sig.lte_snr_tenth_db == 64);
    assert(sig.has_nr5g && sig.nr5g_rsrp_dbm == -94 && sig.nr5g_snr_tenth_db == 150);
    assert(sig.has_nr5g_rsrq && sig.nr5g_rsrq_db == -11);
}

int main(void) {
    test_mac_derivation();
    test_eth_shim();
    test_qmi_codec();
    /* Verify NAS PLMN description rejects raw non-UTF-8 and unpacks GSM-7 cleanly. */
    {
        /* "CHN-CT" packed as 7-bit GSM septets: C(43) H(48) N(4e) -(2d) C(43) T(54) */
        const uint8_t plmn_gsm7[11] = {
            0xcc, 0x01, /* MCC=460 */
            0x0b, 0x00, /* MNC=11 */
            0x06,       /* desc len=6 */
            0x43, 0xa4, 0xb3, 0x35, 0xa4, 0x02
        };
        uint8_t sdu[64];
        size_t slen = cellular_qmi_begin(sdu, sizeof(sdu), 9u, CELLULAR_QMI_NAS_GET_SERV_SYS);
        const uint8_t sys[6] = {1u, 2u, 1u, 2u, 1u, 12u};
        slen = cellular_qmi_put_tlv(sdu, sizeof(sdu), slen, 0x01u, sys, sizeof(sys));
        slen = cellular_qmi_put_tlv(sdu, sizeof(sdu), slen, 0x12u, plmn_gsm7, sizeof(plmn_gsm7));
        slen = cellular_qmi_finish(sdu, slen);
        sdu[0] = CELLULAR_QMI_FLAG_RESPONSE;
        CellularQmiMsg msg;
        assert(cellular_qmi_parse(sdu, slen, &msg));
        CellularNasServingInfo nas;
        assert(cellular_qmi_parse_nas_serving(&msg, &nas));
        assert(nas.mcc == 460u && nas.mnc == 11u);
        assert(strcmp(nas.desc, "CHN-CT") == 0);
    }
    {
        /* Raw invalid high bytes (0xff 0xfe) must not leak into desc as invalid UTF-8. */
        const uint8_t plmn_bad[7] = {0xcc, 0x01, 0x0b, 0x00, 0x02, 0xff, 0xfe};
        uint8_t sdu[64];
        size_t slen = cellular_qmi_begin(sdu, sizeof(sdu), 10u, CELLULAR_QMI_NAS_GET_SERV_SYS);
        const uint8_t sys[6] = {1u, 2u, 1u, 2u, 1u, 12u};
        slen = cellular_qmi_put_tlv(sdu, sizeof(sdu), slen, 0x01u, sys, sizeof(sys));
        slen = cellular_qmi_put_tlv(sdu, sizeof(sdu), slen, 0x12u, plmn_bad, sizeof(plmn_bad));
        slen = cellular_qmi_finish(sdu, slen);
        sdu[0] = CELLULAR_QMI_FLAG_RESPONSE;
        CellularQmiMsg msg;
        assert(cellular_qmi_parse(sdu, slen, &msg));
        CellularNasServingInfo nas;
        assert(cellular_qmi_parse_nas_serving(&msg, &nas));
        assert(nas.desc[0] == '\0');
    }
    printf("PASS: test_cellular_host (MAC, EthShim, ARP/ND RFC8200, QMI UIM/DMS/NAS/WDS)\n");
    return 0;
}
