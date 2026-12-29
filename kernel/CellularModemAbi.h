/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Shared kernel <-> userspace ABI for the generic CellularModemControl
 * IOUserClient. Pure C11, no IOKit/OS dependencies.
 */
#ifndef CELLULAR_MODEM_ABI_H
#define CELLULAR_MODEM_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CELLULAR_ABI_VERSION          1u
#define CELLULAR_SERVICE_NAME         "CellularModemControl"
#define CELLULAR_ETH_PROP_IFNAME      "IOInterfaceName"

/* Reserved userspace QRTR local port range (disjoint from kernel 0x100..0x1ff). */
#define CELLULAR_QRTR_PORT_MIN        0x4000u
#define CELLULAR_QRTR_PORT_MAX        0x40ffu
#define CELLULAR_QRTR_MAX_PACKET      3840u
#define CELLULAR_QRTR_MAX_SERVICES    64u

#define CELLULAR_MIN_MTU              1280u
#define CELLULAR_MAX_MTU              1492u

enum CellularSelector {
    kCellularSelGetStatus       = 0, /* struct out: CellularStatusSnapshot */
    kCellularSelQrtrRegister    = 1, /* scalar in: local_port, service, instance */
    kCellularSelQrtrSend        = 2, /* struct in: CellularQrtrSendReq */
    kCellularSelQrtrPoll        = 3, /* struct out: CellularQrtrEvent */
    kCellularSelQrtrLookup      = 4, /* struct out: CellularQrtrServiceList */
    kCellularSelRequestDataPort = 5, /* no args */
    kCellularSelSetLinkConfig   = 6, /* struct in: CellularLinkConfig */
    kCellularSelClearLink       = 7, /* no args */
};

enum CellularEventKind {
    kCellularEventNone       = 0,
    kCellularEventPacket     = 1,
    kCellularEventSrvAdded   = 2,
    kCellularEventSrvRemoved = 3,
    kCellularEventLinkUp     = 4,
    kCellularEventLinkDown   = 5,
};

typedef struct CellularStatusSnapshot {
    uint32_t abi_version;
    uint32_t modem_powered;
    uint32_t modem_ready;
    uint32_t qrtr_up;
    uint32_t qrtr_services;
    uint32_t qrtr_rx;
    uint32_t qrtr_tx;
    uint32_t wan_ready;
    int32_t  data_port_status; /* 0 = ready, EAGAIN = pending, else errno */
    uint32_t ep_type;
    uint32_t wan_tx_ep;
    uint32_t wan_rx_ep;
    uint32_t default_mux_id;
    uint32_t max_mtu;
    uint32_t eth_link_up;
    uint32_t eth_mtu;
    uint32_t prefer_wifi_primary;
    uint32_t reserved0;
    uint64_t wan_tx_packets;
    uint64_t wan_rx_packets;
    uint64_t wan_dropped;
    uint64_t eth_tx_packets;
    uint64_t eth_rx_packets;
    uint64_t eth_arp_replies;
    uint64_t eth_nd_replies;
    uint32_t ipv4_addr;        /* network byte order */
    uint32_t ipv4_mask;        /* network byte order */
    uint32_t ipv4_gw;          /* network byte order */
    uint32_t has_ipv6;
    uint8_t  ipv6_gw[16];
    char     ifname[16];
} CellularStatusSnapshot;

typedef struct CellularQrtrService {
    uint32_t service;
    uint32_t instance;
    uint32_t node;
    uint32_t port;
} CellularQrtrService;

typedef struct CellularQrtrServiceList {
    uint32_t count;
    uint32_t total_available;
    CellularQrtrService entries[CELLULAR_QRTR_MAX_SERVICES];
} CellularQrtrServiceList;

typedef struct CellularQrtrSendReq {
    uint32_t local_port;
    uint32_t dst_node;
    uint32_t dst_port;
    uint32_t length;
    uint8_t  data[CELLULAR_QRTR_MAX_PACKET];
} CellularQrtrSendReq;

typedef struct CellularQrtrEvent {
    uint32_t kind;      /* CellularEventKind */
    uint32_t local_port;
    uint32_t node;
    uint32_t port;
    uint32_t service;
    uint32_t instance;
    uint32_t length;
    uint32_t dropped;
    uint8_t  data[CELLULAR_QRTR_MAX_PACKET];
} CellularQrtrEvent;

typedef struct CellularLinkConfig {
    uint32_t link_up;
    uint32_t mux_id;
    uint32_t mtu;
    uint32_t has_ipv4;
    uint32_t ipv4_addr;   /* network byte order */
    uint32_t ipv4_mask;   /* network byte order */
    uint32_t ipv4_gw;     /* network byte order */
    uint32_t has_ipv6;
    uint8_t  ipv6_gw[16]; /* network byte order */
} CellularLinkConfig;

#ifdef __cplusplus
}
#endif

#endif /* CELLULAR_MODEM_ABI_H */
