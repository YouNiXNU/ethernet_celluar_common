/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Pure C11 L3 raw-IP (IPv4/IPv6) <-> L2 Ethernet frame shim.
 * Zero OS/kernel/board dependencies; host-testable under ASan/UBSan.
 */
#ifndef CELLULAR_ETH_SHIM_H
#define CELLULAR_ETH_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CELLULAR_ETH_HDR_LEN      14u
#define CELLULAR_ETH_TYPE_IPV4    0x0800u
#define CELLULAR_ETH_TYPE_ARP     0x0806u
#define CELLULAR_ETH_TYPE_IPV6    0x86DDu
#define CELLULAR_ETH_ARP_LEN      42u
#define CELLULAR_ETH_NA_LEN       86u

typedef struct CellularEthConfig {
    uint8_t  host_mac[6];
    uint8_t  gw_mac[6];
    uint32_t mtu;          /* clamped to [1280, 1492] */
    bool     link_up;
    bool     has_ipv4;
    uint32_t ipv4_addr;    /* network byte order */
    uint32_t ipv4_gw;      /* network byte order */
    bool     has_ipv6;
    uint8_t  ipv6_gw[16];  /* network byte order */
} CellularEthConfig;

typedef enum CellularEthTxKind {
    kCellularTxDrop = 0,
    kCellularTxForwardIp = 1,
    kCellularTxLocalReply = 2,
} CellularEthTxKind;

typedef struct CellularEthTxAction {
    CellularEthTxKind kind;
    int      err;          /* 0 or POSIX errno (never EPERM!) */
    uint32_t ip_version;   /* 4 or 6 for ForwardIp */
    size_t   ip_offset;    /* offset into input frame */
    size_t   ip_len;       /* payload length to transmit */
    size_t   reply_len;    /* bytes written to reply_buf (for LocalReply) */
    uint8_t  is_nd_reply;  /* 1 = ICMPv6 NA, 0 = ARP reply */
    uint8_t  reply_buf[128];
} CellularEthTxAction;

/* Deterministic locally-administered unicast MAC derived from chip_seed + role_tag. */
void cellular_eth_derive_mac(uint64_t chip_seed, uint32_t role_tag, uint8_t mac[6]);

/* Fixed locally-administered synthetic gateway MAC (02:00:00:43:45:01). */
void cellular_eth_gateway_mac(uint8_t mac[6]);

/* Classify an outgoing Ethernet frame from the OS network stack. */
void cellular_eth_classify_tx(const uint8_t *frame, size_t frame_len,
                              const CellularEthConfig *cfg,
                              CellularEthTxAction *out);

/* Wrap an incoming raw IPv4/IPv6 packet in a 14-byte Ethernet header.
 * Returns total Ethernet frame bytes written, or 0 on invalid input/overflow. */
size_t cellular_eth_wrap_rx(const uint8_t *ip_data, size_t ip_len,
                            const uint8_t dst_mac[6], const uint8_t src_mac[6],
                            uint8_t *out_frame, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* CELLULAR_ETH_SHIM_H */
