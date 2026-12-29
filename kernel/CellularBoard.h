/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Generic board-to-transport contract for exposing a Qualcomm-style raw-IP
 * cellular baseband as a native OS Ethernet interface controlled by a
 * userspace QMI daemon. Contains zero SoC addresses, firmware filenames,
 * or legacy OS cellular-daemon dependencies.
 */
#ifndef CELLULAR_BOARD_H
#define CELLULAR_BOARD_H

#include <stdbool.h>
#include <stdint.h>
#include "CellularModemAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CellularBoardConfig {
    const char *board_name;
    const char *modem_firmware_path;
    const char *ipa_firmware_path;
    uint64_t smem_base;
    uint32_t smem_bytes;
    uint64_t mutex_base;
    uint64_t modem_base;
    uint32_t modem_bytes;
    uint64_t ipa_regs_base;
    uint32_t ipa_regs_bytes;
    uint64_t gsi_regs_base;
    uint32_t gsi_regs_bytes;
    uint64_t smmu_base;
    uint32_t smmu_bytes;
    uint32_t ipa_smmu_sid;
    uint32_t ep_type;       /* QMI WDS endpoint type (e.g. 2 = EMBEDDED) */
    uint32_t wan_tx_ep;     /* AP -> modem producer endpoint ID */
    uint32_t wan_rx_ep;     /* modem -> AP consumer endpoint ID */
    uint32_t default_mux_id;
    uint32_t max_mtu;       /* clamped to <= CELLULAR_MAX_MTU (1492) */
    uint32_t mac_role_tag;  /* XOR/FNV salt keeping cellular MAC distinct from Wi-Fi */
    bool prefer_wifi_primary;
} CellularBoardConfig;

typedef void (*CellularQrtrServerCallback)(void *ctx, uint32_t service, uint32_t instance,
                                           uint32_t node, uint32_t port, bool added);
typedef void (*CellularQrtrPacketCallback)(void *ctx, uint32_t local_port, uint32_t src_node,
                                           uint32_t src_port, const uint8_t *data, uint32_t bytes);
typedef void (*CellularQrtrLinkCallback)(void *ctx, bool up);
typedef void (*CellularWanRxCallback)(void *ctx, uint32_t mux_id, const uint8_t *ip_data,
                                      uint32_t ip_bytes, uint32_t ip_version);

typedef struct CellularModemOps {
    /* Snapshot real hardware/transport state; never fabricate readiness. */
    void (*get_status)(CellularStatusSnapshot *out);
    /* Register a local QRTR client port within [CELLULAR_QRTR_PORT_MIN, CELLULAR_QRTR_PORT_MAX]. */
    int (*qrtr_register)(uint32_t local_port, uint32_t service, uint32_t instance);
    /* Thread-safe enqueue of a QRTR packet drained on the transport owner thread. */
    int (*qrtr_send)(uint32_t local_port, uint32_t dst_node, uint32_t dst_port,
                     const uint8_t *data, uint32_t bytes);
    /* Copy discovered remote QRTR services up to cap entries; returns total copied. */
    uint32_t (*qrtr_list_services)(CellularQrtrService *out, uint32_t cap);
    /* Request board DPM/WDA data-port negotiation on the owner thread. */
    void (*request_data_port)(void);
    /* Returns 0 when negotiated, EAGAIN pending, or negative/positive errno. */
    int (*data_port_status)(void);
    /* Returns true only when underlying hardware DMA/QMI data path is armed. */
    bool (*wan_ready)(void);
    /* Transmit one raw IPv4/IPv6 packet on mux_id; returns 0 or errno (never EPERM). */
    int (*wan_send)(uint32_t mux_id, const uint8_t *ip_data, uint32_t ip_bytes);
    /* Install generic callbacks for userspace QRTR tap and decoded WAN RX. */
    void (*set_qrtr_tap)(CellularQrtrServerCallback server_cb,
                         CellularQrtrPacketCallback packet_cb,
                         CellularQrtrLinkCallback link_cb,
                         void *ctx);
    void (*set_wan_rx)(CellularWanRxCallback rx_cb, void *ctx);
    /* Optional board startup hook (e.g. spawn worker gated by boot arg). */
    void (*start_optional)(void);
} CellularModemOps;

/* Weak hook implemented by the board-specific backend. */
#if defined(__APPLE__)
#define CELLULAR_WEAK_IMPORT __attribute__((weak_import))
#else
#define CELLULAR_WEAK_IMPORT __attribute__((weak))
#endif
const CellularBoardConfig *cellular_board_config(void) CELLULAR_WEAK_IMPORT;
const CellularModemOps *cellular_board_modem_ops(void) CELLULAR_WEAK_IMPORT;

#ifdef __cplusplus
}
#endif

#endif /* CELLULAR_BOARD_H */
