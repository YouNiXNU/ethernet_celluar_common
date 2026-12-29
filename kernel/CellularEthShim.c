/* SPDX-License-Identifier: AGPL-3.0-only */
#include "CellularEthShim.h"
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif
#include <string.h>

static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static uint16_t ipv6_icmp_checksum(const uint8_t src[16], const uint8_t dst[16],
                                   const uint8_t *icmp, size_t len) {
    uint32_t sum = 0u;
    size_t i;
    for (i = 0; i < 16; i += 2) sum += rd_be16(src + i);
    for (i = 0; i < 16; i += 2) sum += rd_be16(dst + i);
    sum += (uint32_t)((len >> 16) & 0xffffu);
    sum += (uint32_t)(len & 0xffffu);
    sum += 58u; /* IPv6 next header: ICMPv6 */
    for (i = 0; i + 1 < len; i += 2) {
        if (i == 2) continue; /* skip checksum field */
        sum += rd_be16(icmp + i);
    }
    if (len & 1u) sum += (uint32_t)icmp[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)(~sum & 0xffffu);
}

void cellular_eth_derive_mac(uint64_t chip_seed, uint32_t role_tag, uint8_t mac[6]) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    unsigned i;
    for (i = 0; i < 8u; ++i) {
        hash = (hash ^ (uint8_t)(chip_seed >> (8u * i))) * 0x100000001b3ULL;
    }
    for (i = 0; i < 4u; ++i) {
        hash = (hash ^ (uint8_t)(role_tag >> (8u * i))) * 0x100000001b3ULL;
    }
    for (i = 0; i < 6u; ++i) {
        mac[i] = (uint8_t)(hash >> (8u * i));
    }
    mac[0] = (uint8_t)((mac[0] & 0xfeu) | 0x02u); /* locally administered unicast */
}

void cellular_eth_gateway_mac(uint8_t mac[6]) {
    mac[0] = 0x02u;
    mac[1] = 0x00u;
    mac[2] = 0x00u;
    mac[3] = 0x43u;
    mac[4] = 0x45u;
    mac[5] = 0x01u;
}

static bool build_arp_reply(const uint8_t *frame, size_t len,
                            const CellularEthConfig *cfg, CellularEthTxAction *out) {
    if (!cfg->has_ipv4 || !cfg->ipv4_gw || len < CELLULAR_ETH_ARP_LEN) return false;
    const uint8_t *arp = frame + CELLULAR_ETH_HDR_LEN;
    /* HTYPE=Ethernet(1), PTYPE=IPv4(0x0800), HLEN=6, PLEN=4, OPER=Request(1) */
    if (rd_be16(arp) != 1u || rd_be16(arp + 2) != CELLULAR_ETH_TYPE_IPV4 ||
        arp[4] != 6u || arp[5] != 4u || rd_be16(arp + 6) != 1u) {
        return false;
    }
    uint32_t tpa = 0;
    memcpy(&tpa, arp + 24, 4);
    if (tpa != cfg->ipv4_gw) return false;

    uint8_t *r = out->reply_buf;
    memset(r, 0, CELLULAR_ETH_ARP_LEN);
    memcpy(r + 0, arp + 8, 6);        /* dst MAC = requester SHA */
    memcpy(r + 6, cfg->gw_mac, 6);    /* src MAC = synthetic gateway */
    wr_be16(r + 12, CELLULAR_ETH_TYPE_ARP);

    uint8_t *ra = r + CELLULAR_ETH_HDR_LEN;
    wr_be16(ra + 0, 1u);
    wr_be16(ra + 2, CELLULAR_ETH_TYPE_IPV4);
    ra[4] = 6u;
    ra[5] = 4u;
    wr_be16(ra + 6, 2u);              /* OPER = Reply */
    memcpy(ra + 8, cfg->gw_mac, 6);   /* SHA = gw_mac */
    memcpy(ra + 14, &cfg->ipv4_gw, 4);/* SPA = gw_ipv4 */
    memcpy(ra + 18, arp + 8, 6);      /* THA = requester SHA */
    memcpy(ra + 24, arp + 14, 4);     /* TPA = requester SPA */

    out->kind = kCellularTxLocalReply;
    out->err = 0;
    out->reply_len = CELLULAR_ETH_ARP_LEN;
    out->is_nd_reply = 0u;
    return true;
}

static bool is_gw_ipv6_match(const uint8_t target[16], const uint8_t gw[16]) {
    if (memcmp(target, gw, 16) == 0) return true;
    /* Also allow matching the fe80:: link-local interface ID if gw shares the low 64 bits. */
    if (target[0] == 0xfeu && target[1] == 0x80u &&
        memcmp(target + 8, gw + 8, 8) == 0) {
        bool nonzero = false;
        for (int i = 8; i < 16; ++i) {
            if (gw[i] != 0u) { nonzero = true; break; }
        }
        return nonzero;
    }
    return false;
}

static bool build_nd_reply(const uint8_t *frame, size_t len,
                           const CellularEthConfig *cfg, CellularEthTxAction *out) {
    if (!cfg->has_ipv6 || len < CELLULAR_ETH_HDR_LEN + 40u + 24u) return false;
    const uint8_t *ip6 = frame + CELLULAR_ETH_HDR_LEN;
    if ((ip6[0] >> 4) != 6u || ip6[6] != 58u) return false; /* ICMPv6 */
    const uint16_t payload_len = rd_be16(ip6 + 4);
    if (payload_len < 24u || len < CELLULAR_ETH_HDR_LEN + 40u + payload_len) return false;
    const uint8_t *icmp = ip6 + 40u;
    if (icmp[0] != 135u || icmp[1] != 0u) return false; /* Neighbor Solicitation */
    const uint8_t *target = icmp + 8u;
    if (!is_gw_ipv6_match(target, cfg->ipv6_gw)) return false;

    uint8_t *r = out->reply_buf;
    memset(r, 0, CELLULAR_ETH_NA_LEN);
    memcpy(r + 0, frame + 6, 6);      /* dst MAC = requester */
    memcpy(r + 6, cfg->gw_mac, 6);    /* src MAC = synthetic gateway */
    wr_be16(r + 12, CELLULAR_ETH_TYPE_IPV6);

    uint8_t *rip6 = r + CELLULAR_ETH_HDR_LEN;
    rip6[0] = 0x60u;
    wr_be16(rip6 + 4, 32u);           /* 24B NA + 8B Target Link-Layer Address option */
    rip6[6] = 58u;                    /* ICMPv6 */
    rip6[7] = 255u;                   /* RFC 4861 requires Hop Limit = 255 */
    memcpy(rip6 + 8, target, 16);     /* src = solicited target address */
    memcpy(rip6 + 24, ip6 + 8, 16);   /* dst = NS source */

    uint8_t *na = rip6 + 40u;
    na[0] = 136u;                     /* Neighbor Advertisement */
    na[1] = 0u;
    na[4] = 0xe0u;                    /* Router | Solicited | Override */
    memcpy(na + 8, target, 16);
    na[24] = 2u;                      /* Option: Target Link-Layer Address */
    na[25] = 1u;                      /* Length: 8 bytes */
    memcpy(na + 26, cfg->gw_mac, 6);

    const uint16_t csum = ipv6_icmp_checksum(rip6 + 8, rip6 + 24, na, 32u);
    wr_be16(na + 2, csum);

    out->kind = kCellularTxLocalReply;
    out->err = 0;
    out->reply_len = CELLULAR_ETH_NA_LEN;
    out->is_nd_reply = 1u;
    return true;
}

void cellular_eth_classify_tx(const uint8_t *frame, size_t frame_len,
                              const CellularEthConfig *cfg,
                              CellularEthTxAction *out) {
    memset(out, 0, sizeof(*out));
    out->kind = kCellularTxDrop;
    if (!frame || !cfg || frame_len < CELLULAR_ETH_HDR_LEN) {
        out->err = EINVAL;
        return;
    }
    if (!cfg->link_up) {
        out->err = ENETDOWN;
        return;
    }
    const uint16_t eth_type = rd_be16(frame + 12);
    if (eth_type == CELLULAR_ETH_TYPE_ARP) {
        if (build_arp_reply(frame, frame_len, cfg, out)) return;
        out->err = 0; /* ignore unrelated ARP broadcasts cleanly */
        return;
    }
    const uint32_t max_mtu = (cfg->mtu >= 1280u && cfg->mtu <= 1492u) ? cfg->mtu : 1492u;
    const size_t ip_len = frame_len - CELLULAR_ETH_HDR_LEN;
    const uint8_t *ip = frame + CELLULAR_ETH_HDR_LEN;

    if (eth_type == CELLULAR_ETH_TYPE_IPV4) {
        if (ip_len < 20u || (ip[0] >> 4) != 4u) {
            out->err = EINVAL;
            return;
        }
        const uint16_t total = rd_be16(ip + 2);
        const size_t eff_len = (total >= 20u && (size_t)total <= ip_len) ? (size_t)total : ip_len;
        if (eff_len > max_mtu) {
            out->err = EMSGSIZE;
            return;
        }
        out->kind = kCellularTxForwardIp;
        out->err = 0;
        out->ip_version = 4u;
        out->ip_offset = CELLULAR_ETH_HDR_LEN;
        out->ip_len = eff_len;
        return;
    }
    if (eth_type == CELLULAR_ETH_TYPE_IPV6) {
        if (ip_len < 40u || (ip[0] >> 4) != 6u) {
            out->err = EINVAL;
            return;
        }
        if (build_nd_reply(frame, frame_len, cfg, out)) return;
        const uint16_t plen = rd_be16(ip + 4);
        const size_t total = 40u + (size_t)plen;
        const size_t eff_len = (total >= 40u && total <= ip_len) ? total : ip_len;
        if (eff_len > max_mtu) {
            out->err = EMSGSIZE;
            return;
        }
        out->kind = kCellularTxForwardIp;
        out->err = 0;
        out->ip_version = 6u;
        out->ip_offset = CELLULAR_ETH_HDR_LEN;
        out->ip_len = eff_len;
        return;
    }
    out->err = EPROTONOSUPPORT;
}

size_t cellular_eth_wrap_rx(const uint8_t *ip_data, size_t ip_len,
                            const uint8_t dst_mac[6], const uint8_t src_mac[6],
                            uint8_t *out_frame, size_t out_cap) {
    if (!ip_data || !dst_mac || !src_mac || !out_frame || ip_len == 0u) return 0u;
    const uint8_t ver = (uint8_t)(ip_data[0] >> 4);
    uint16_t eth_type = 0u;
    if (ver == 4u && ip_len >= 20u) {
        eth_type = CELLULAR_ETH_TYPE_IPV4;
    } else if (ver == 6u && ip_len >= 40u) {
        eth_type = CELLULAR_ETH_TYPE_IPV6;
    } else {
        return 0u;
    }
    if (ip_len > out_cap || out_cap - ip_len < CELLULAR_ETH_HDR_LEN) return 0u;
    memcpy(out_frame + 0, dst_mac, 6);
    memcpy(out_frame + 6, src_mac, 6);
    wr_be16(out_frame + 12, eth_type);
    memcpy(out_frame + CELLULAR_ETH_HDR_LEN, ip_data, ip_len);
    return CELLULAR_ETH_HDR_LEN + ip_len;
}
