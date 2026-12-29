/* SPDX-License-Identifier: AGPL-3.0-only */
#include "CellularQmi.h"
#include <string.h>

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    wr_le16(p, (uint16_t)(v & 0xffffu));
    wr_le16(p + 2, (uint16_t)(v >> 16));
}

/* Convert a QMI host-order LE IPv4 value into network byte order (big-endian bytes). */
static inline uint32_t qmi_ipv4_to_nbo(const uint8_t *le4) {
    uint8_t be[4] = {le4[3], le4[2], le4[1], le4[0]};
    uint32_t out = 0u;
    memcpy(&out, be, 4);
    return out;
}

size_t cellular_qmi_begin(uint8_t *buf, size_t cap, uint16_t txn, uint16_t msg_id) {
    if (!buf || cap < 7u) return 0u;
    buf[0] = CELLULAR_QMI_FLAG_REQUEST;
    wr_le16(buf + 1, txn);
    wr_le16(buf + 3, msg_id);
    wr_le16(buf + 5, 0u);
    return 7u;
}

size_t cellular_qmi_put_tlv(uint8_t *buf, size_t cap, size_t cur_len,
                            uint8_t tag, const void *val, uint16_t val_len) {
    if (!buf || cur_len < 7u || cur_len > cap || (cap - cur_len) < (size_t)val_len + 3u) return 0u;
    if (val_len > 0u && !val) return 0u;
    buf[cur_len] = tag;
    wr_le16(buf + cur_len + 1, val_len);
    if (val_len > 0u) memcpy(buf + cur_len + 3, val, val_len);
    return cur_len + 3u + val_len;
}

size_t cellular_qmi_finish(uint8_t *buf, size_t cur_len) {
    if (!buf || cur_len < 7u || (cur_len - 7u) > 0xffffu) return 0u;
    wr_le16(buf + 5, (uint16_t)(cur_len - 7u));
    return cur_len;
}

bool cellular_qmi_parse(const uint8_t *buf, size_t len, CellularQmiMsg *out) {
    if (!buf || !out || len < 7u) return false;
    const uint16_t tlv_len = rd_le16(buf + 5);
    if ((size_t)tlv_len != len - 7u) return false;
    /* Validate complete TLV framing before exposing pointers. */
    size_t off = 0u;
    const uint8_t *tlvs = buf + 7;
    while (off < tlv_len) {
        if (tlv_len - off < 3u) return false;
        const uint16_t item_len = rd_le16(tlvs + off + 1);
        if (item_len > (tlv_len - off - 3u)) return false;
        off += 3u + item_len;
    }
    out->type = buf[0];
    out->txn = rd_le16(buf + 1);
    out->msg_id = rd_le16(buf + 3);
    out->tlv_len = tlv_len;
    out->tlvs = tlvs;
    return true;
}

const uint8_t *cellular_qmi_find_tlv(const CellularQmiMsg *msg, uint8_t tag, uint16_t *len_out) {
    if (!msg || !msg->tlvs) return NULL;
    size_t off = 0u;
    while (off + 3u <= msg->tlv_len) {
        const uint8_t t = msg->tlvs[off];
        const uint16_t l = rd_le16(msg->tlvs + off + 1);
        if (l > msg->tlv_len - off - 3u) return NULL;
        if (t == tag) {
            if (len_out) *len_out = l;
            return msg->tlvs + off + 3u;
        }
        off += 3u + l;
    }
    return NULL;
}

uint16_t cellular_qmi_result(const CellularQmiMsg *msg) {
    uint16_t len = 0u;
    const uint8_t *r = cellular_qmi_find_tlv(msg, 0x02u, &len);
    if (!r || len != 4u) return 0xffffu;
    if (rd_le16(r) == 0u) return 0u;
    const uint16_t err = rd_le16(r + 2);
    return err ? err : 0xffffu;
}

size_t cellular_qmi_build_empty_req(uint8_t *buf, size_t cap, uint16_t txn, uint16_t msg_id) {
    size_t n = cellular_qmi_begin(buf, cap, txn, msg_id);
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_dms_set_mode(uint8_t *buf, size_t cap, uint16_t txn, uint8_t mode) {
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_DMS_SET_OPER_MODE);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x01u, &mode, 1u);
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_wds_bind_mux(uint8_t *buf, size_t cap, uint16_t txn,
                                       uint32_t ep_type, uint32_t iface_id, uint8_t mux_id) {
    uint8_t ep[8];
    wr_le32(ep, ep_type);
    wr_le32(ep + 4, iface_id);
    uint32_t client_type = 1u; /* HSUSB / standard embedded AP client */
    uint8_t ct_le[4];
    wr_le32(ct_le, client_type);
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_WDS_BIND_MUX_PORT);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x10u, ep, sizeof(ep));
    n = cellular_qmi_put_tlv(buf, cap, n, 0x11u, &mux_id, 1u);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x13u, ct_le, sizeof(ct_le));
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_wds_set_ip_family(uint8_t *buf, size_t cap, uint16_t txn, uint8_t family) {
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_WDS_SET_IP_FAMILY);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x01u, &family, 1u);
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_wds_start_net(uint8_t *buf, size_t cap, uint16_t txn,
                                        const char *apn, uint8_t ip_family) {
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_WDS_START_NET);
    if (apn && apn[0]) {
        const size_t alen = strlen(apn);
        if (alen > 100u) return 0u;
        n = cellular_qmi_put_tlv(buf, cap, n, 0x14u, apn, (uint16_t)alen);
    }
    if (ip_family == 4u || ip_family == 6u) {
        n = cellular_qmi_put_tlv(buf, cap, n, 0x19u, &ip_family, 1u);
    }
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_wds_stop_net(uint8_t *buf, size_t cap, uint16_t txn, uint32_t pd_handle) {
    uint8_t h[4];
    wr_le32(h, pd_handle);
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_WDS_STOP_NET);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x01u, h, sizeof(h));
    return cellular_qmi_finish(buf, n);
}

size_t cellular_qmi_build_wds_get_settings(uint8_t *buf, size_t cap, uint16_t txn, uint32_t mask) {
    uint8_t m[4];
    wr_le32(m, mask);
    size_t n = cellular_qmi_begin(buf, cap, txn, CELLULAR_QMI_WDS_GET_SETTINGS);
    n = cellular_qmi_put_tlv(buf, cap, n, 0x10u, m, sizeof(m));
    return cellular_qmi_finish(buf, n);
}

bool cellular_qmi_parse_dms_mode(const CellularQmiMsg *msg, uint8_t *mode_out) {
    if (!mode_out) return false;
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x01u, &len);
    if (!v || len != 1u) return false;
    *mode_out = v[0];
    return true;
}

bool cellular_qmi_parse_uim_cards(const CellularQmiMsg *msg, CellularUimCardInfo *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->present_slot = 0xffu;
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x10u, &len);
    if (!v || len < 9u) return false;
    /* TLV 0x10 layout: [0..3] index_gw_pri/sec/1x, [4..7] index, [8] num_cards */
    out->num_cards = v[8];
    size_t off = 9u;
    for (uint8_t c = 0u; c < out->num_cards; ++c) {
        if (len - off < 6u) return (c > 0u);
        const uint8_t cstate = v[off];
        const uint8_t cerror = v[off + 4u];
        const uint8_t num_apps = v[off + 5u];
        off += 6u;
        if (c == 0u) {
            out->first_card_state = cstate;
            out->first_card_error = cerror;
        }
        if (c < 2u) {
            out->card_states[c] = cstate;
            out->card_errors[c] = cerror;
        }
        if (cstate == 1u && out->present_slot == 0xffu) {
            out->present_slot = c;
        }
        for (uint8_t a = 0u; a < num_apps; ++a) {
            if (len - off < 14u) return true;
            const uint8_t app_state = v[off + 1u];
            const uint8_t aid_len = v[off + 6u];
            if (aid_len > 32u || len - off < (size_t)(14u + aid_len)) return true;
            if (cstate == 1u && !out->has_present_app) {
                out->has_present_app = true;
                out->first_app_state = app_state;
            }
            off += (size_t)(14u + aid_len);
        }
    }
    return true;
}

static void copy_qmi_text_utf8(const uint8_t *src, size_t len, char *dst, size_t cap);

bool cellular_qmi_parse_nas_serving(const CellularQmiMsg *msg, CellularNasServingInfo *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x01u, &len);
    if (!v || len < 5u) return false;
    out->reg_state = v[0];
    out->cs_attach = v[1];
    out->ps_attach = v[2];
    out->selected_net = v[3];
    out->radio_if_count = v[4];
    if (out->radio_if_count > 0u && len >= 6u) {
        out->primary_rat = v[5];
    }
    uint16_t plen = 0u;
    const uint8_t *plmn = cellular_qmi_find_tlv(msg, 0x12u, &plen);
    if (plmn && plen >= 5u) {
        out->mcc = rd_le16(plmn);
        out->mnc = rd_le16(plmn + 2);
        const uint8_t dlen = plmn[4];
        const size_t avail = (size_t)(plen - 5u);
        const size_t raw_len = ((size_t)dlen < avail) ? (size_t)dlen : avail;
        copy_qmi_text_utf8(plmn + 5, raw_len, out->desc, sizeof(out->desc));
    }
    return true;
}

bool cellular_qmi_parse_wds_start(const CellularQmiMsg *msg, uint32_t *handle_out) {
    if (!handle_out) return false;
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x01u, &len);
    if (!v || len != 4u) return false;
    *handle_out = rd_le32(v);
    return true;
}

bool cellular_qmi_parse_wds_settings(const CellularQmiMsg *msg, CellularWdsSettings *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    uint16_t len = 0u;
    const uint8_t *v = NULL;

    v = cellular_qmi_find_tlv(msg, 0x1eu, &len);
    if (v && len == 4u) {
        out->ipv4_addr = qmi_ipv4_to_nbo(v);
        out->has_ipv4 = (out->ipv4_addr != 0u);
    }
    v = cellular_qmi_find_tlv(msg, 0x21u, &len);
    if (v && len == 4u) out->ipv4_mask = qmi_ipv4_to_nbo(v);
    v = cellular_qmi_find_tlv(msg, 0x20u, &len);
    if (v && len == 4u) out->ipv4_gw = qmi_ipv4_to_nbo(v);
    v = cellular_qmi_find_tlv(msg, 0x15u, &len);
    if (v && len == 4u) out->ipv4_dns1 = qmi_ipv4_to_nbo(v);
    v = cellular_qmi_find_tlv(msg, 0x16u, &len);
    if (v && len == 4u) out->ipv4_dns2 = qmi_ipv4_to_nbo(v);

    v = cellular_qmi_find_tlv(msg, 0x25u, &len);
    if (v && len == 17u) {
        memcpy(out->ipv6_addr, v, 16);
        out->ipv6_prefix_len = v[16];
        out->has_ipv6 = true;
    }
    v = cellular_qmi_find_tlv(msg, 0x26u, &len);
    if (v && len >= 16u) memcpy(out->ipv6_gw, v, 16);
    v = cellular_qmi_find_tlv(msg, 0x27u, &len);
    if (v && len == 16u) memcpy(out->ipv6_dns1, v, 16);
    v = cellular_qmi_find_tlv(msg, 0x28u, &len);
    if (v && len == 16u) memcpy(out->ipv6_dns2, v, 16);

    v = cellular_qmi_find_tlv(msg, 0x29u, &len);
    if (v && len == 4u) out->mtu = rd_le32(v);
    return out->has_ipv4 || out->has_ipv6;
}

static bool is_valid_utf8_printable(const uint8_t *src, size_t len) {
    size_t i = 0u;
    while (i < len) {
        const uint8_t b = src[i];
        if (b == 0u) return true;
        if (b >= 0x20u && b < 0x7fu) {
            ++i;
        } else if ((b & 0xe0u) == 0xc0u && i + 1u < len &&
                   (src[i + 1u] & 0xc0u) == 0x80u && b >= 0xc2u) {
            i += 2u;
        } else if ((b & 0xf0u) == 0xe0u && i + 2u < len &&
                   (src[i + 1u] & 0xc0u) == 0x80u &&
                   (src[i + 2u] & 0xc0u) == 0x80u) {
            i += 3u;
        } else if ((b & 0xf8u) == 0xf0u && i + 3u < len &&
                   (src[i + 1u] & 0xc0u) == 0x80u &&
                   (src[i + 2u] & 0xc0u) == 0x80u &&
                   (src[i + 3u] & 0xc0u) == 0x80u && b <= 0xf4u) {
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

static bool try_unpack_gsm7_ascii(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!len || cap < 2u) return false;
    const size_t max_chars = (len * 8u) / 7u;
    size_t out = 0u;
    for (size_t s = 0u; s < max_chars && out + 1u < cap; ++s) {
        const size_t bit = s * 7u;
        const size_t byte_idx = bit / 8u;
        const unsigned shift = (unsigned)(bit % 8u);
        uint16_t val = (uint16_t)(src[byte_idx] >> shift);
        if (shift > 1u && byte_idx + 1u < len) {
            val |= (uint16_t)((uint16_t)src[byte_idx + 1u] << (8u - shift));
        }
        const uint8_t ch = (uint8_t)(val & 0x7fu);
        /* Ignore trailing GSM-7 padding CR (0x0d) at very end. */
        if (ch == 0x0du && s + 1u == max_chars) break;
        if (ch < 0x20u || ch >= 0x7fu) return false;
        dst[out++] = (char)ch;
    }
    dst[out] = '\0';
    return out > 0u;
}

static void copy_qmi_text_utf8(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (!src || len == 0u) return;
    /* Stop at first NUL byte if present. */
    size_t eff = 0u;
    while (eff < len && src[eff] != 0u) ++eff;
    if (eff == 0u) return;
    if (is_valid_utf8_printable(src, eff)) {
        size_t copy = (eff < cap - 1u) ? eff : (cap - 1u);
        /* Never split a multi-byte UTF-8 character at cap boundary. */
        while (copy > 0u && copy < eff && (src[copy] & 0xc0u) == 0x80u) --copy;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
        return;
    }
    if (try_unpack_gsm7_ascii(src, eff, dst, cap)) return;
    size_t out = 0u;
    for (size_t i = 0u; i < eff && out + 1u < cap; ++i) {
        if (src[i] >= 0x20u && src[i] < 0x7fu) dst[out++] = (char)src[i];
    }
    dst[out] = '\0';
}

static void copy_qmi_ascii(const uint8_t *src, uint16_t len, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    size_t out = 0u;
    for (uint16_t i = 0u; i < len && out + 1u < cap; ++i) {
        const uint8_t c = src[i];
        if (c == 0u) break;
        if (c >= 32u && c < 127u) dst[out++] = (char)c;
    }
    dst[out] = '\0';
}

bool cellular_qmi_parse_dms_revision(const CellularQmiMsg *msg, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x01u, &len);
    if (!v || len == 0u) return false;
    copy_qmi_ascii(v, len, out, cap);
    return out[0] != '\0';
}

bool cellular_qmi_parse_dms_msisdn(const CellularQmiMsg *msg, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    uint16_t len = 0u;
    const uint8_t *v = cellular_qmi_find_tlv(msg, 0x01u, &len);
    if (!v || len == 0u) return false;
    copy_qmi_ascii(v, len, out, cap);
    return out[0] != '\0';
}

bool cellular_qmi_parse_dms_ids(const CellularQmiMsg *msg, CellularDeviceIds *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    uint16_t len = 0u;
    const uint8_t *v = NULL;
    bool any = false;
    v = cellular_qmi_find_tlv(msg, 0x10u, &len);
    if (v && len > 0u) { copy_qmi_ascii(v, len, out->esn, sizeof(out->esn)); any |= (out->esn[0] != '\0'); }
    v = cellular_qmi_find_tlv(msg, 0x11u, &len);
    if (v && len > 0u) { copy_qmi_ascii(v, len, out->imei, sizeof(out->imei)); any |= (out->imei[0] != '\0'); }
    v = cellular_qmi_find_tlv(msg, 0x12u, &len);
    if (v && len > 0u) { copy_qmi_ascii(v, len, out->meid, sizeof(out->meid)); any |= (out->meid[0] != '\0'); }
    v = cellular_qmi_find_tlv(msg, 0x13u, &len);
    if (v && len > 0u) { copy_qmi_ascii(v, len, out->imeisv, sizeof(out->imeisv)); any |= (out->imeisv[0] != '\0'); }
    return any;
}

bool cellular_qmi_parse_nas_signal_info(const CellularQmiMsg *msg, CellularSignalInfo *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    uint16_t len = 0u;
    const uint8_t *v = NULL;
    bool any = false;

    v = cellular_qmi_find_tlv(msg, 0x10u, &len); /* GSM: int8 rssi */
    if (v && len >= 1u) {
        out->has_gsm = true;
        out->gsm_rssi_dbm = (int8_t)v[0];
        any = true;
    }
    v = cellular_qmi_find_tlv(msg, 0x12u, &len); /* WCDMA: int8 rssi, int16 ecio */
    if (v && len >= 3u) {
        out->has_wcdma = true;
        out->wcdma_rssi_dbm = (int8_t)v[0];
        out->wcdma_ecio_half_db = (int16_t)rd_le16(v + 1);
        any = true;
    }
    v = cellular_qmi_find_tlv(msg, 0x14u, &len); /* LTE: int8 rssi, int8 rsrq, int16 rsrp, int16 snr */
    if (v && len >= 6u) {
        out->has_lte = true;
        out->lte_rssi_dbm = (int8_t)v[0];
        out->lte_rsrq_db = (int8_t)v[1];
        out->lte_rsrp_dbm = (int16_t)rd_le16(v + 2);
        out->lte_snr_tenth_db = (int16_t)rd_le16(v + 4);
        any = true;
    }
    v = cellular_qmi_find_tlv(msg, 0x17u, &len); /* 5G: int16 rsrp, int16 snr */
    if (v && len >= 4u) {
        const int16_t rsrp = (int16_t)rd_le16(v);
        const int16_t snr = (int16_t)rd_le16(v + 2);
        if (rsrp != (int16_t)0x8000 || snr != (int16_t)0x8000) {
            out->has_nr5g = true;
            out->nr5g_rsrp_dbm = rsrp;
            out->nr5g_snr_tenth_db = snr;
            any = true;
        }
    }
    v = cellular_qmi_find_tlv(msg, 0x18u, &len); /* 5G extended: int16 rsrq */
    if (v && len >= 2u) {
        const int16_t rsrq = (int16_t)rd_le16(v);
        if (rsrq != (int16_t)0x8000) {
            out->has_nr5g_rsrq = true;
            out->nr5g_rsrq_db = rsrq;
            any = true;
        }
    }
    return any;
}
