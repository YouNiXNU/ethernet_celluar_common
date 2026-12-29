/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Generic macOS IOEthernetController + IOEthernetInterface + IOUserClient
 * exposing a raw-IP cellular baseband (via CellularBoard.h / CellularModemOps)
 * as a secondary Ethernet interface (Wi-Fi stays primary).
 *
 * Zero SoC addresses, firmware filenames, or legacy cellular-daemon dependencies.
 */
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <net/if.h>

#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>

#include "CellularBoard.h"
#include "CellularEthShim.h"
#include "CellularModemAbi.h"

#ifndef CELLULAR_ETHERNET_CONTROLLER_SIZE
#error "CELLULAR_ETHERNET_CONTROLLER_SIZE must match selected IONetworkingFamily ABI"
#endif
#ifndef CELLULAR_ETHERNET_INTERFACE_SIZE
#error "CELLULAR_ETHERNET_INTERFACE_SIZE must match selected IONetworkingFamily ABI"
#endif

static_assert(sizeof(IOEthernetController) == CELLULAR_ETHERNET_CONTROLLER_SIZE);
static_assert(sizeof(IOEthernetInterface) == CELLULAR_ETHERNET_INTERFACE_SIZE);

extern kmod_info_t g_kernel_kmod_info;
extern "C" void cellular_ethernet_initialize(void) __asm__("__GLOBAL__sub_I_CellularMacEthernet.cpp");

static const CellularBoardConfig *gBoard = nullptr;
static const CellularModemOps *gOps = nullptr;

static IOLock *gStateLock = nullptr;
static CellularEthConfig gEthCfg{};
static uint32_t gActiveMux = 1u;
static uint32_t gIpv4Mask = 0u;
static char gIfName[16]{};
static uint64_t gEthTxPackets = 0;
static uint64_t gEthRxPackets = 0;
static uint64_t gEthArpReplies = 0;
static uint64_t gEthNdReplies = 0;

static constexpr unsigned kEventRingCap = 32u;
static IOLock *gEventLock = nullptr;
static CellularQrtrEvent *gEventRing = nullptr;
static unsigned gEventHead = 0;
static unsigned gEventCount = 0;
static uint32_t gEventDropped = 0;
static uint32_t gClientOpenCount = 0;
static bool gOwnedPorts[CELLULAR_QRTR_PORT_MAX - CELLULAR_QRTR_PORT_MIN + 1u]{};

static void pushEvent(const CellularQrtrEvent &ev)
{
    if (!gEventLock) return;
    IOLockLock(gEventLock);
    if (!gEventRing || !gClientOpenCount) {
        IOLockUnlock(gEventLock);
        return;
    }
    if (gEventCount >= kEventRingCap) {
        ++gEventDropped;
        IOLockUnlock(gEventLock);
        return;
    }
    const unsigned slot = (gEventHead + gEventCount) % kEventRingCap;
    gEventRing[slot] = ev;
    ++gEventCount;
    IOLockUnlock(gEventLock);
}

static void onQrtrServer(void *, uint32_t service, uint32_t instance,
                         uint32_t node, uint32_t port, bool added)
{
    CellularQrtrEvent ev{};
    ev.kind = added ? kCellularEventSrvAdded : kCellularEventSrvRemoved;
    ev.service = service;
    ev.instance = instance;
    ev.node = node;
    ev.port = port;
    pushEvent(ev);
}

static void onQrtrPacket(void *, uint32_t local_port, uint32_t src_node,
                         uint32_t src_port, const uint8_t *data, uint32_t bytes)
{
    if (local_port < CELLULAR_QRTR_PORT_MIN || local_port > CELLULAR_QRTR_PORT_MAX) return;
    if (!data || !bytes || bytes > CELLULAR_QRTR_MAX_PACKET) return;
    CellularQrtrEvent ev{};
    ev.kind = kCellularEventPacket;
    ev.local_port = local_port;
    ev.node = src_node;
    ev.port = src_port;
    ev.length = bytes;
    memcpy(ev.data, data, bytes);
    pushEvent(ev);
}

static void onQrtrLink(void *, bool up)
{
    CellularQrtrEvent ev{};
    ev.kind = up ? kCellularEventLinkUp : kCellularEventLinkDown;
    pushEvent(ev);
}

static bool readChipSeed(uint64_t &seed)
{
    seed = 0;
    auto chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    auto identity = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    if (identity && identity->getLength() == sizeof(seed)) {
        memcpy(&seed, identity->getBytesNoCopy(), sizeof(seed));
    }
    OSSafeReleaseNULL(chosen);
    return seed != 0;
}

class CellularEthernetInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(CellularEthernetInterface)

public:
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override
    {
        /* Deliberately keep standard Ethernet subfamily (NOT Wi-Fi). */
        const auto result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            char name[16]{};
            snprintf(name, sizeof(name), "%s%u", getNamePrefix(), getUnitNumber());
            setProperty(CELLULAR_ETH_PROP_IFNAME, name);
            if (gStateLock) {
                IOLockLock(gStateLock);
                strlcpy(gIfName, name, sizeof(gIfName));
                IOLockUnlock(gStateLock);
            }
            IOLog("CellularEthernet: native ifnet attached as %s (Wi-Fi preferred)\n", name);
        }
        return result;
    }
};

OSDefineMetaClassAndStructors(CellularEthernetInterface, IOEthernetInterface)

class CellularEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(CellularEthernet)

    IONetworkInterface *interface = nullptr;
    const IONetworkMedium *medium = nullptr;
    IOEthernetAddress hostAddr{};
    bool enabled = false;
    bool linkUp = false;

    void updateLinkLocked(bool up, uint32_t mtu)
    {
        linkUp = up;
        const bool active = enabled && linkUp;
        setLinkStatus(kIONetworkLinkValid | (active ? kIONetworkLinkActive : 0),
                      active ? medium : nullptr,
                      active ? (100ULL * 1000 * 1000) : 0);
        if (ifnet_t ifp = bsdInterface()) {
            if (mtu >= CELLULAR_MIN_MTU && mtu <= CELLULAR_MAX_MTU) {
                (void)ifnet_set_mtu(ifp, mtu);
            }
        }
        setProperty("CellularLinkReason", active ? "active" : "unplugged");
        if (interface) {
            interface->setProperty("CellularLinkReason", active ? "active" : "unplugged");
        }
        IOLog("CellularEthernet: link %s (enabled=%d wds=%d mtu=%u state=%s)\n",
              active ? "active" : "down", enabled ? 1 : 0, linkUp ? 1 : 0, mtu,
              active ? "active" : "unplugged");
    }

    void injectFrame(const uint8_t *bytes, size_t len)
    {
        const ifnet_t ifp = bsdInterface();
        if (!ifp || !interface || !bytes ||
            len < CELLULAR_ETH_HDR_LEN || len > (CELLULAR_ETH_HDR_LEN + CELLULAR_MAX_MTU)) {
            return;
        }
        /* 2-byte lead aligns IP header to 4B, and populate m_len on every mbuf
         * in the chain so IONetworkInterface::inputPacket never strips 14B from an m_len==0 head. */
        enum : size_t { kIpAlign = 2u };
        mbuf_t pkt = nullptr;
        if (mbuf_allocpacket(MBUF_DONTWAIT, len + kIpAlign, nullptr, &pkt) != 0 || !pkt) return;
        size_t done = 0;
        bool first = true;
        for (mbuf_t n = pkt; n && done < len; n = mbuf_next(n)) {
            size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
            if (first) {
                if (room < kIpAlign + CELLULAR_ETH_HDR_LEN) break;
                mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kIpAlign, 0);
                room -= kIpAlign;
            }
            const size_t take = (len - done < room) ? (len - done) : room;
            memcpy(mbuf_data(n), bytes + done, take);
            mbuf_setlen(n, take);
            done += take;
            first = false;
        }
        if (done != len || mbuf_len(pkt) < CELLULAR_ETH_HDR_LEN) {
            mbuf_freem(pkt);
            return;
        }
        mbuf_pkthdr_setlen(pkt, len);
        mbuf_pkthdr_setrcvif(pkt, ifp);
        if (interface->inputPacket(pkt, 0, 0, nullptr) != 0) {
            ifnet_stat_increment_in(ifp, 1, static_cast<uint32_t>(len), 0);
        } else {
            mbuf_freem(pkt);
        }
    }

public:
    bool start(IOService *provider) override
    {
        uint64_t seed = 0;
        if (!readChipSeed(seed)) seed = 0x43454c4c554c4152ULL;
        const uint32_t roleTag = (gBoard && gBoard->mac_role_tag) ? gBoard->mac_role_tag : 0x43454c4cu;
        cellular_eth_derive_mac(seed, roleTag, hostAddr.bytes);
        uint8_t gwMac[6]{};
        cellular_eth_gateway_mac(gwMac);

        if (gStateLock) {
            IOLockLock(gStateLock);
            memset(&gEthCfg, 0, sizeof(gEthCfg));
            memcpy(gEthCfg.host_mac, hostAddr.bytes, 6);
            memcpy(gEthCfg.gw_mac, gwMac, 6);
            gEthCfg.mtu = (gBoard && gBoard->max_mtu >= CELLULAR_MIN_MTU && gBoard->max_mtu <= CELLULAR_MAX_MTU)
                              ? gBoard->max_mtu
                              : CELLULAR_MAX_MTU;
            gActiveMux = (gBoard && gBoard->default_mux_id >= 1u && gBoard->default_mux_id <= 4u)
                             ? gBoard->default_mux_id
                             : 1u;
            IOLockUnlock(gStateLock);
        }

        if (!IOEthernetController::start(provider)) return false;

        OSSharedPtr<OSDictionary> media(OSDictionary::withCapacity(1), OSNoRetain);
        OSSharedPtr<IONetworkMedium> autoMed(
            IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto), 100ULL * 1000 * 1000), OSNoRetain);
        if (media && autoMed && IONetworkMedium::addMedium(media.get(), autoMed.get()) &&
            publishMediumDictionary(media.get())) {
            medium = IONetworkMedium::getMediumWithType(getMediumDictionary(), autoMed->getType());
        }

        /* Deliberately mark NOT builtin / NOT primary so macOS prefers Wi-Fi (en0). */
        if (medium && setSelectedMedium(medium) &&
            setProperty("IOBuiltin", false) &&
            setProperty("IOPrimaryInterface", false) &&
            setProperty("CellularPrimaryRank", "Last") &&
            attachInterface(&interface, false)) {
            interface->setProperty("IOBuiltin", false);
            interface->setProperty("IOPrimaryInterface", false);
            interface->setProperty("CellularInterface", true);
            interface->setProperty("CellularPrimaryRank", "Last");
            setProperty("CellularLinkReason", "unplugged");
            interface->setProperty("CellularLinkReason", "unplugged");
            if (auto gate = getCommandGate()) {
                gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                    static_cast<CellularEthernet *>(owner)->updateLinkLocked(false, CELLULAR_MAX_MTU);
                    return kIOReturnSuccess;
                });
            }
            interface->registerService();
            return true;
        }
        IOEthernetController::stop(provider);
        return false;
    }

    void stop(IOService *provider) override
    {
        if (interface) {
            detachInterface(interface);
            OSSafeReleaseNULL(interface);
        }
        IOEthernetController::stop(provider);
    }

    /* No output queue and no advertised HW offloads (QMAPv5 runs software checksums). */
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IONetworkInterface *createInterface() override
    {
        auto made = OSTypeAlloc(CellularEthernetInterface);
        if (made && !made->init(this)) OSSafeReleaseNULL(made);
        return made;
    }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override
    {
        if (!out) return kIOReturnBadArgument;
        *out = hostAddr;
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override
    {
        enabled = true;
        if (gStateLock) {
            IOLockLock(gStateLock);
            const bool up = gEthCfg.link_up;
            const uint32_t mtu = gEthCfg.mtu;
            IOLockUnlock(gStateLock);
            updateLinkLocked(up, mtu);
        }
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface *) override
    {
        enabled = false;
        updateLinkLocked(false, CELLULAR_MAX_MTU);
        return kIOReturnSuccess;
    }

    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }

    UInt32 outputPacket(mbuf_t packet, void *) override
    {
        if (!packet) return static_cast<UInt32>(EINVAL);
        const size_t total = mbuf_pkthdr_len(packet);
        if (total < CELLULAR_ETH_HDR_LEN || total > 1536u) {
            mbuf_freem(packet);
            return static_cast<UInt32>(total > 1536u ? EMSGSIZE : EINVAL);
        }
        uint8_t frame[1536];
        if (mbuf_copydata(packet, 0, total, frame) != 0) {
            mbuf_freem(packet);
            return static_cast<UInt32>(EIO);
        }
        mbuf_freem(packet);

        CellularEthConfig cfg{};
        uint32_t mux = 1u;
        if (!gStateLock) return static_cast<UInt32>(ENETDOWN);
        IOLockLock(gStateLock);
        cfg = gEthCfg;
        mux = gActiveMux;
        IOLockUnlock(gStateLock);

        CellularEthTxAction action{};
        cellular_eth_classify_tx(frame, total, &cfg, &action);
        if (action.kind == kCellularTxLocalReply) {
            IOLockLock(gStateLock);
            if (action.is_nd_reply) ++gEthNdReplies;
            else ++gEthArpReplies;
            IOLockUnlock(gStateLock);
            injectFrame(action.reply_buf, action.reply_len);
            return 0u;
        }
        if (action.kind == kCellularTxForwardIp) {
            if (!gOps || !gOps->wan_send) return static_cast<UInt32>(ENETDOWN);
            const int rc = gOps->wan_send(mux, frame + action.ip_offset, static_cast<uint32_t>(action.ip_len));
            if (rc == 0) {
                IOLockLock(gStateLock);
                ++gEthTxPackets;
                IOLockUnlock(gStateLock);
                if (ifnet_t ifp = bsdInterface()) {
                    ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(action.ip_len), 0);
                }
            }
            /* Return real POSIX errno (never kIOReturnOutputDropped == EPERM). */
            return static_cast<UInt32>(rc > 0 ? rc : (rc < 0 ? EIO : 0));
        }
        return static_cast<UInt32>(action.err > 0 ? action.err : 0);
    }

    void receiveRawIp(uint32_t mux, const uint8_t *ip_data, uint32_t ip_bytes)
    {
        if (!ip_data || !ip_bytes || ip_bytes > CELLULAR_MAX_MTU || !gStateLock) return;
        CellularEthConfig cfg{};
        uint32_t activeMux = 0u;
        IOLockLock(gStateLock);
        cfg = gEthCfg;
        activeMux = gActiveMux;
        IOLockUnlock(gStateLock);
        if (!cfg.link_up || mux != activeMux) return;

        uint8_t frame[CELLULAR_ETH_HDR_LEN + CELLULAR_MAX_MTU];
        const size_t flen = cellular_eth_wrap_rx(ip_data, ip_bytes, cfg.host_mac, cfg.gw_mac,
                                                 frame, sizeof(frame));
        if (!flen) return;
        IOLockLock(gStateLock);
        ++gEthRxPackets;
        IOLockUnlock(gStateLock);
        injectFrame(frame, flen);
    }

    void applyLinkConfig(const CellularLinkConfig &lc)
    {
        const uint32_t maxMtu = (gBoard && gBoard->max_mtu >= CELLULAR_MIN_MTU && gBoard->max_mtu <= CELLULAR_MAX_MTU)
                                    ? gBoard->max_mtu
                                    : CELLULAR_MAX_MTU;
        const uint32_t effMtu = (lc.mtu >= CELLULAR_MIN_MTU && lc.mtu <= maxMtu) ? lc.mtu : maxMtu;
        const uint32_t effMux = (lc.mux_id >= 1u && lc.mux_id <= 4u) ? lc.mux_id : 1u;

        if (gStateLock) {
            IOLockLock(gStateLock);
            gEthCfg.link_up = (lc.link_up != 0u);
            gEthCfg.mtu = effMtu;
            gEthCfg.has_ipv4 = (lc.has_ipv4 != 0u);
            gEthCfg.ipv4_addr = lc.ipv4_addr;
            gEthCfg.ipv4_gw = lc.ipv4_gw;
            gIpv4Mask = lc.ipv4_mask;
            gEthCfg.has_ipv6 = (lc.has_ipv6 != 0u);
            memcpy(gEthCfg.ipv6_gw, lc.ipv6_gw, 16);
            gActiveMux = effMux;
            IOLockUnlock(gStateLock);
        }
        struct UpdateArgs { bool up; uint32_t mtu; } args{lc.link_up != 0u, effMtu};
        if (auto gate = getCommandGate()) {
            gate->runAction([](OSObject *owner, void *p, void *, void *, void *) -> IOReturn {
                auto *a = static_cast<UpdateArgs *>(p);
                static_cast<CellularEthernet *>(owner)->updateLinkLocked(a->up, a->mtu);
                return kIOReturnSuccess;
            }, &args);
        }
    }

    void clearLink()
    {
        CellularLinkConfig empty{};
        applyLinkConfig(empty);
    }

    ifnet_t bsdInterface() const { return interface ? interface->getIfnet() : nullptr; }
    bool isLinkUp() const { return linkUp; }
    bool isEnabled() const { return enabled; }
};

OSDefineMetaClassAndStructors(CellularEthernet, IOEthernetController)

static CellularEthernet *gEthController = nullptr;

static void onWanRx(void *, uint32_t mux_id, const uint8_t *ip_data, uint32_t ip_bytes, uint32_t)
{
    if (CellularEthernet *eth = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE)) {
        eth->receiveRawIp(mux_id, ip_data, ip_bytes);
    }
}

class CellularModemUserClient : public IOUserClient {
    OSDeclareDefaultStructors(CellularModemUserClient)

    bool ownsSession = false;

    void releaseSession()
    {
        if (!ownsSession) return;
        ownsSession = false;
        if (gEthController) gEthController->clearLink();
        if (gEventLock) {
            IOLockLock(gEventLock);
            if (gClientOpenCount > 0) --gClientOpenCount;
            if (gClientOpenCount == 0 && gEventRing) {
                IOFreeData(gEventRing, sizeof(CellularQrtrEvent) * kEventRingCap);
                gEventRing = nullptr;
                gEventHead = gEventCount = 0;
            }
            memset(gOwnedPorts, 0, sizeof(gOwnedPorts));
            IOLockUnlock(gEventLock);
        }
        IOLog("CellularModemControl: client closed (unplugged)\n");
    }

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override
    {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type)) return false;
        if (!gEventLock) return false;
        IOLockLock(gEventLock);
        if (gClientOpenCount != 0) {
            IOLockUnlock(gEventLock);
            return false;
        }
        gEventRing = static_cast<CellularQrtrEvent *>(IOMallocData(sizeof(CellularQrtrEvent) * kEventRingCap));
        if (!gEventRing) {
            IOLockUnlock(gEventLock);
            return false;
        }
        bzero(gEventRing, sizeof(CellularQrtrEvent) * kEventRingCap);
        gEventHead = gEventCount = 0;
        gEventDropped = 0;
        memset(gOwnedPorts, 0, sizeof(gOwnedPorts));
        gClientOpenCount = 1u;
        ownsSession = true;
        IOLockUnlock(gEventLock);
        IOLog("CellularModemControl: client opened\n");
        return true;
    }

    IOReturn clientClose() override
    {
        releaseSession();
        terminate();
        return kIOReturnSuccess;
    }

    void free() override
    {
        releaseSession();
        IOUserClient::free();
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args || !gOps) return kIOReturnBadArgument;

        switch (selector) {
            case kCellularSelGetStatus: {
                if (!args->structureOutput || args->structureOutputSize < sizeof(CellularStatusSnapshot)) {
                    return kIOReturnBadArgument;
                }
                CellularStatusSnapshot snap{};
                snap.abi_version = CELLULAR_ABI_VERSION;
                if (gOps->get_status) gOps->get_status(&snap);
                if (gBoard) {
                    snap.ep_type = gBoard->ep_type;
                    snap.wan_tx_ep = gBoard->wan_tx_ep;
                    snap.wan_rx_ep = gBoard->wan_rx_ep;
                    snap.default_mux_id = gBoard->default_mux_id;
                    snap.max_mtu = gBoard->max_mtu;
                    snap.prefer_wifi_primary = gBoard->prefer_wifi_primary ? 1u : 0u;
                }
                if (gStateLock) {
                    IOLockLock(gStateLock);
                    snap.eth_link_up = gEthCfg.link_up ? 1u : 0u;
                    snap.eth_mtu = gEthCfg.mtu;
                    snap.eth_tx_packets = gEthTxPackets;
                    snap.eth_rx_packets = gEthRxPackets;
                    snap.eth_arp_replies = gEthArpReplies;
                    snap.eth_nd_replies = gEthNdReplies;
                    snap.ipv4_addr = gEthCfg.ipv4_addr;
                    snap.ipv4_mask = gIpv4Mask;
                    snap.ipv4_gw = gEthCfg.ipv4_gw;
                    snap.has_ipv6 = gEthCfg.has_ipv6 ? 1u : 0u;
                    memcpy(snap.ipv6_gw, gEthCfg.ipv6_gw, 16);
                    strlcpy(snap.ifname, gIfName, sizeof(snap.ifname));
                    IOLockUnlock(gStateLock);
                }
                memcpy(args->structureOutput, &snap, sizeof(snap));
                args->structureOutputSize = sizeof(snap);
                return kIOReturnSuccess;
            }
            case kCellularSelQrtrRegister: {
                if (!args->scalarInput || args->scalarInputCount != 3u || !gOps->qrtr_register) {
                    return kIOReturnBadArgument;
                }
                const uint32_t localPort = static_cast<uint32_t>(args->scalarInput[0]);
                const uint32_t service = static_cast<uint32_t>(args->scalarInput[1]);
                const uint32_t instance = static_cast<uint32_t>(args->scalarInput[2]);
                if (localPort < CELLULAR_QRTR_PORT_MIN || localPort > CELLULAR_QRTR_PORT_MAX) {
                    return kIOReturnBadArgument;
                }
                const int rc = gOps->qrtr_register(localPort, service, instance);
                if (rc != 0) return kIOReturnError;
                if (gEventLock) {
                    IOLockLock(gEventLock);
                    gOwnedPorts[localPort - CELLULAR_QRTR_PORT_MIN] = true;
                    IOLockUnlock(gEventLock);
                }
                return kIOReturnSuccess;
            }
            case kCellularSelQrtrSend: {
                if (!args->structureInput || args->structureInputSize < sizeof(CellularQrtrSendReq) ||
                    !gOps->qrtr_send) {
                    return kIOReturnBadArgument;
                }
                const auto *req = static_cast<const CellularQrtrSendReq *>(args->structureInput);
                if (req->local_port < CELLULAR_QRTR_PORT_MIN || req->local_port > CELLULAR_QRTR_PORT_MAX ||
                    !req->length || req->length > CELLULAR_QRTR_MAX_PACKET) {
                    return kIOReturnBadArgument;
                }
                bool owned = false;
                if (gEventLock) {
                    IOLockLock(gEventLock);
                    owned = gOwnedPorts[req->local_port - CELLULAR_QRTR_PORT_MIN];
                    IOLockUnlock(gEventLock);
                }
                if (!owned) return kIOReturnNotPermitted;
                const int rc = gOps->qrtr_send(req->local_port, req->dst_node, req->dst_port,
                                               req->data, req->length);
                return rc == 0 ? kIOReturnSuccess : kIOReturnNotReady;
            }
            case kCellularSelQrtrPoll: {
                if (!args->structureOutput || args->structureOutputSize < sizeof(CellularQrtrEvent)) {
                    return kIOReturnBadArgument;
                }
                CellularQrtrEvent ev{};
                if (gEventLock) {
                    IOLockLock(gEventLock);
                    ev.dropped = gEventDropped;
                    if (gEventRing && gEventCount > 0) {
                        ev = gEventRing[gEventHead];
                        ev.dropped = gEventDropped;
                        gEventHead = (gEventHead + 1u) % kEventRingCap;
                        --gEventCount;
                    } else {
                        ev.kind = kCellularEventNone;
                    }
                    IOLockUnlock(gEventLock);
                }
                memcpy(args->structureOutput, &ev, sizeof(ev));
                args->structureOutputSize = sizeof(ev);
                return kIOReturnSuccess;
            }
            case kCellularSelQrtrLookup: {
                if (!args->structureOutput || args->structureOutputSize < sizeof(CellularQrtrServiceList)) {
                    return kIOReturnBadArgument;
                }
                CellularQrtrServiceList list{};
                if (gOps->qrtr_list_services) {
                    list.count = gOps->qrtr_list_services(list.entries, CELLULAR_QRTR_MAX_SERVICES);
                    list.total_available = list.count;
                }
                memcpy(args->structureOutput, &list, sizeof(list));
                args->structureOutputSize = sizeof(list);
                return kIOReturnSuccess;
            }
            case kCellularSelRequestDataPort: {
                if (gOps->request_data_port) gOps->request_data_port();
                return kIOReturnSuccess;
            }
            case kCellularSelSetLinkConfig: {
                if (!args->structureInput || args->structureInputSize < sizeof(CellularLinkConfig)) {
                    return kIOReturnBadArgument;
                }
                const auto *lc = static_cast<const CellularLinkConfig *>(args->structureInput);
                if (!gEthController) return kIOReturnNotReady;
                gEthController->applyLinkConfig(*lc);
                return kIOReturnSuccess;
            }
            case kCellularSelClearLink: {
                if (gEthController) gEthController->clearLink();
                return kIOReturnSuccess;
            }
            default:
                return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(CellularModemUserClient, IOUserClient)

class CellularModemControl : public IOService {
    OSDeclareDefaultStructors(CellularModemControl)

public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override
    {
        if (type != 0 || !handler) return kIOReturnUnsupported;
        auto *client = OSTypeAlloc(CellularModemUserClient);
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(owningTask, securityID, type)) {
            client->release();
            return kIOReturnExclusiveAccess;
        }
        if (!client->attach(this) || !client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(CellularModemControl, IOService)

extern "C" bool cellular_macos_start(const CellularBoardConfig *board, const CellularModemOps *ops)
{
    if (!board || !ops) return false;
    static uint32_t started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) return true;

    gBoard = board;
    gOps = ops;
    if (!gStateLock) gStateLock = IOLockAlloc();
    if (!gEventLock) gEventLock = IOLockAlloc();
    if (!gStateLock || !gEventLock) return false;

    const auto loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        IOLog("CellularEthernet SKIP: IONetworkingFamily unavailable (%#x)\n", loaded);
        return false;
    }
    OSSharedPtr<const OSSymbol> ctrlName(OSSymbol::withCStringNoCopy("IOEthernetController"), OSNoRetain);
    OSSharedPtr<const OSSymbol> ifaceName(OSSymbol::withCStringNoCopy("IOEthernetInterface"), OSNoRetain);
    const auto ctrlMeta = ctrlName ? OSMetaClass::getMetaClassWithName(ctrlName.get()) : nullptr;
    const auto ifaceMeta = ifaceName ? OSMetaClass::getMetaClassWithName(ifaceName.get()) : nullptr;
    if (!ctrlMeta || ctrlMeta->getClassSize() != CELLULAR_ETHERNET_CONTROLLER_SIZE ||
        !ifaceMeta || ifaceMeta->getClassSize() != CELLULAR_ETHERNET_INTERFACE_SIZE) {
        IOLog("CellularEthernet SKIP: networking metaclass ABI mismatch\n");
        return false;
    }

    auto reg = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!reg) return false;
    cellular_ethernet_initialize();
    if (OSMetaClass::postModLoad(reg) != kOSReturnSuccess) {
        IOLog("CellularEthernet FAIL: subclass registration\n");
        return false;
    }

    auto parent = IOService::getResourceService();
    auto eth = OSTypeAlloc(CellularEthernet);
    if (!parent || !eth || !eth->init(nullptr) || !eth->attach(parent) || !eth->start(parent)) {
        if (eth) { eth->detach(parent); eth->release(); }
        IOLog("CellularEthernet FAIL: controller start\n");
        return false;
    }
    __atomic_store_n(&gEthController, eth, __ATOMIC_RELEASE);

    auto ctrl = OSTypeAlloc(CellularModemControl);
    if (!ctrl || !ctrl->init(nullptr) || !ctrl->attach(parent) || !ctrl->start(parent)) {
        OSSafeReleaseNULL(ctrl);
        IOLog("CellularModemControl FAIL: service start\n");
        return false;
    }
    ctrl->setProperty("BoardName", board->board_name ? board->board_name : "unknown");
    ctrl->setProperty("CellularPrimaryRank", board->prefer_wifi_primary ? "Last" : "Default");
    ctrl->setProperty("ABIVersion", CELLULAR_ABI_VERSION, 32);
    ctrl->registerService();
    IOLog("CellularModemControl: published (board=%s rank=%s)\n",
          board->board_name ? board->board_name : "unknown",
          board->prefer_wifi_primary ? "Last" : "Default");

    if (ops->set_qrtr_tap) ops->set_qrtr_tap(onQrtrServer, onQrtrPacket, onQrtrLink, nullptr);
    if (ops->set_wan_rx) ops->set_wan_rx(onWanRx, nullptr);
    if (ops->start_optional) ops->start_optional();
    return true;
}

extern "C" void cellular_macos_report(void)
{
    char ifname[16]{};
    uint32_t mux = 0, mtu = 0;
    bool hasV4 = false, hasV6 = false;
    uint64_t tx = 0, rx = 0, arp = 0, nd = 0;
    if (gStateLock) {
        IOLockLock(gStateLock);
        strlcpy(ifname, gIfName, sizeof(ifname));
        mux = gActiveMux;
        mtu = gEthCfg.mtu;
        hasV4 = gEthCfg.has_ipv4;
        hasV6 = gEthCfg.has_ipv6;
        tx = gEthTxPackets;
        rx = gEthRxPackets;
        arp = gEthArpReplies;
        nd = gEthNdReplies;
        IOLockUnlock(gStateLock);
    }
    uint32_t clients = 0, dropped = 0;
    unsigned queued = 0;
    if (gEventLock) {
        IOLockLock(gEventLock);
        clients = gClientOpenCount;
        queued = gEventCount;
        dropped = gEventDropped;
        IOLockUnlock(gEventLock);
    }
    CellularEthernet *eth = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    const bool en = eth ? eth->isEnabled() : false;
    const bool up = eth ? eth->isLinkUp() : false;
    IOLog("CellularEthernet snapshot: if=%s enabled=%d wds=%d state=%s clients=%u mux=%u mtu=%u v4=%d v6=%d tx=%llu rx=%llu arp=%llu nd=%llu events=%u dropped=%u\n",
          ifname[0] ? ifname : "(none)", en ? 1 : 0, up ? 1 : 0,
          (en && up) ? "active" : "unplugged", clients, mux, mtu,
          hasV4 ? 1 : 0, hasV6 ? 1 : 0,
          (unsigned long long)tx, (unsigned long long)rx,
          (unsigned long long)arp, (unsigned long long)nd,
          queued, dropped);
}
