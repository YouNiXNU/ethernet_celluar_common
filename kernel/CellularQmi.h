/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Pure C11 Qualcomm QMI wire TLV codec and message builders/parsers for the
 * userspace cellular daemon (UIM / DMS / NAS / WDS). Public wire layout
 * matching libqmi service definitions. Zero OS/board dependencies.
 */
#ifndef CELLULAR_QMI_H
#define CELLULAR_QMI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard QMI QRTR service IDs */
#define CELLULAR_QMI_SVC_WDS            0x01u
#define CELLULAR_QMI_SVC_DMS            0x02u
#define CELLULAR_QMI_SVC_NAS            0x03u
#define CELLULAR_QMI_SVC_UIM            0x0bu

/* QMI SDU control flags */
#define CELLULAR_QMI_FLAG_REQUEST       0x00u
#define CELLULAR_QMI_FLAG_RESPONSE      0x02u
#define CELLULAR_QMI_FLAG_INDICATION    0x04u

/* Key QMI message IDs */
#define CELLULAR_QMI_DMS_GET_REVISION   0x0023u
#define CELLULAR_QMI_DMS_GET_MSISDN     0x0024u
#define CELLULAR_QMI_DMS_GET_IDS        0x0025u
#define CELLULAR_QMI_DMS_GET_OPER_MODE  0x002du
#define CELLULAR_QMI_DMS_SET_OPER_MODE  0x002eu
#define CELLULAR_QMI_DMS_ERR_NOT_READY  52u

#define CELLULAR_QMI_NAS_GET_SERV_SYS   0x0024u
#define CELLULAR_QMI_NAS_GET_SIG_INFO   0x004fu

#define CELLULAR_QMI_UIM_GET_CARD_STAT  0x002fu

#define CELLULAR_QMI_WDS_START_NET      0x0020u
#define CELLULAR_QMI_WDS_STOP_NET       0x0021u
#define CELLULAR_QMI_WDS_GET_SETTINGS   0x002du
#define CELLULAR_QMI_WDS_SET_IP_FAMILY  0x004du
#define CELLULAR_QMI_WDS_BIND_MUX_PORT  0x00a2u

typedef struct CellularQmiMsg {
    uint8_t  type;
    uint16_t txn;
    uint16_t msg_id;
    uint16_t tlv_len;
    const uint8_t *tlvs;
} CellularQmiMsg;

typedef struct CellularUimCardInfo {
    uint8_t  num_cards;
    uint8_t  first_card_state; /* 0 = absent, 1 = present, 2 = error */
    uint8_t  first_card_error;
    uint8_t  card_states[2];
    uint8_t  card_errors[2];
    uint8_t  present_slot;     /* 0xff if no card present */
    bool     has_present_app;
    uint8_t  first_app_state;
} CellularUimCardInfo;

typedef struct CellularNasServingInfo {
    uint8_t  reg_state;        /* 0=not reg, 1=registered, 2=searching, 3=denied */
    uint8_t  cs_attach;        /* 1=attached */
    uint8_t  ps_attach;        /* 1=attached */
    uint8_t  selected_net;
    uint8_t  radio_if_count;
    uint8_t  primary_rat;      /* 4=UMTS, 5=CDMA, 8=LTE, 12=NR5G, etc. */
    uint16_t mcc;
    uint16_t mnc;
    char     desc[32];
} CellularNasServingInfo;

typedef struct CellularDeviceIds {
    char     imei[32];
    char     imeisv[32];
    char     meid[32];
    char     esn[32];
} CellularDeviceIds;

typedef struct CellularSignalInfo {
    bool     has_lte;
    int8_t   lte_rssi_dbm;
    int8_t   lte_rsrq_db;
    int16_t  lte_rsrp_dbm;
    int16_t  lte_snr_tenth_db;
    bool     has_nr5g;
    int16_t  nr5g_rsrp_dbm;
    int16_t  nr5g_snr_tenth_db;
    bool     has_nr5g_rsrq;
    int16_t  nr5g_rsrq_db;
    bool     has_gsm;
    int8_t   gsm_rssi_dbm;
    bool     has_wcdma;
    int8_t   wcdma_rssi_dbm;
    int16_t  wcdma_ecio_half_db;
} CellularSignalInfo;

typedef struct CellularWdsSettings {
    bool     has_ipv4;
    uint32_t ipv4_addr;        /* network byte order (ready for in_addr / SCDynamicStore) */
    uint32_t ipv4_mask;        /* network byte order */
    uint32_t ipv4_gw;          /* network byte order */
    uint32_t ipv4_dns1;        /* network byte order */
    uint32_t ipv4_dns2;        /* network byte order */
    bool     has_ipv6;
    uint8_t  ipv6_addr[16];
    uint8_t  ipv6_prefix_len;
    uint8_t  ipv6_gw[16];
    uint8_t  ipv6_dns1[16];
    uint8_t  ipv6_dns2[16];
    uint32_t mtu;
} CellularWdsSettings;

/* Generic QMI TLV helpers */
size_t cellular_qmi_begin(uint8_t *buf, size_t cap, uint16_t txn, uint16_t msg_id);
size_t cellular_qmi_put_tlv(uint8_t *buf, size_t cap, size_t cur_len,
                            uint8_t tag, const void *val, uint16_t val_len);
size_t cellular_qmi_finish(uint8_t *buf, size_t cur_len);

bool cellular_qmi_parse(const uint8_t *buf, size_t len, CellularQmiMsg *out);
const uint8_t *cellular_qmi_find_tlv(const CellularQmiMsg *msg, uint8_t tag, uint16_t *len_out);
/* Returns 0 on success (result TLV == 0), else QMI error code (or 0xffff if malformed/missing). */
uint16_t cellular_qmi_result(const CellularQmiMsg *msg);

/* Request builders (return frame length or 0 if cap too small) */
size_t cellular_qmi_build_empty_req(uint8_t *buf, size_t cap, uint16_t txn, uint16_t msg_id);
size_t cellular_qmi_build_dms_set_mode(uint8_t *buf, size_t cap, uint16_t txn, uint8_t mode);
size_t cellular_qmi_build_wds_bind_mux(uint8_t *buf, size_t cap, uint16_t txn,
                                       uint32_t ep_type, uint32_t iface_id, uint8_t mux_id);
size_t cellular_qmi_build_wds_set_ip_family(uint8_t *buf, size_t cap, uint16_t txn, uint8_t family);
size_t cellular_qmi_build_wds_start_net(uint8_t *buf, size_t cap, uint16_t txn,
                                        const char *apn, uint8_t ip_family);
size_t cellular_qmi_build_wds_stop_net(uint8_t *buf, size_t cap, uint16_t txn, uint32_t pd_handle);
size_t cellular_qmi_build_wds_get_settings(uint8_t *buf, size_t cap, uint16_t txn, uint32_t mask);

/* Response parsers */
bool cellular_qmi_parse_dms_mode(const CellularQmiMsg *msg, uint8_t *mode_out);
bool cellular_qmi_parse_dms_revision(const CellularQmiMsg *msg, char *out, size_t cap);
bool cellular_qmi_parse_dms_msisdn(const CellularQmiMsg *msg, char *out, size_t cap);
bool cellular_qmi_parse_dms_ids(const CellularQmiMsg *msg, CellularDeviceIds *out);
bool cellular_qmi_parse_nas_signal_info(const CellularQmiMsg *msg, CellularSignalInfo *out);
bool cellular_qmi_parse_uim_cards(const CellularQmiMsg *msg, CellularUimCardInfo *out);
bool cellular_qmi_parse_nas_serving(const CellularQmiMsg *msg, CellularNasServingInfo *out);
bool cellular_qmi_parse_wds_start(const CellularQmiMsg *msg, uint32_t *handle_out);
bool cellular_qmi_parse_wds_settings(const CellularQmiMsg *msg, CellularWdsSettings *out);

#ifdef __cplusplus
}
#endif

#endif /* CELLULAR_QMI_H */
