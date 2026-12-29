/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Generic macOS userspace cellular QMI daemon (cellulard).
 *
 * Connects to CellularModemControl via IOKit, drives UIM/DMS/NAS/WDS over
 * the multiplexed QRTR user client, configures the secondary Ethernet data
 * link via kCellularSelSetLinkConfig, and publishes SCDynamicStore session
 * keys with PrimaryRank=Last so Wi-Fi stays strictly preferred.
 *
 * Zero board-specific constants, SoC addresses, or legacy cellular daemons.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>

#include "CellularModemAbi.h"
#include "CellularQmi.h"

/* macOS SystemConfiguration private schema literals (matching IPMonitor/configd). */
static NSString *const kCellularSCPrimaryRankKey = @"PrimaryRank";
static NSString *const kCellularSCPrimaryRankLast = @"Last";

static volatile sig_atomic_t gStopRequested = 0;

static void handleSignal(int) { gStopRequested = 1; }

static void logLine(const char *fmt, ...);

static int countIpv6Prefix(const struct in6_addr *mask)
{
    if (!mask) return 0;
    int bits = 0;
    for (int i = 0; i < 16; ++i) {
        uint8_t b = mask->s6_addr[i];
        while (b & 0x80u) { ++bits; b = static_cast<uint8_t>(b << 1); }
        if (b != 0u) break;
    }
    return bits;
}

static bool logIfState(const char *ifname, const char *tag, bool wantGlobalV6 = false)
{
    if (!ifname || !ifname[0]) return false;
    struct ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0 || !list) {
        logLine("cellulard: ifstate[%s] if=%s getifaddrs errno=%d", tag, ifname, errno);
        return false;
    }
    unsigned int flags = 0;
    int hasV4 = 0, prefix4 = 0, hasV6Ll = 0, hasV6Global = 0, prefix6 = 0;
    for (struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_name || strcmp(p->ifa_name, ifname) != 0) continue;
        flags = p->ifa_flags;
        if (!p->ifa_addr) continue;
        if (p->ifa_addr->sa_family == AF_INET) {
            hasV4 = 1;
            if (p->ifa_netmask && p->ifa_netmask->sa_family == AF_INET) {
                uint32_t m = ntohl(reinterpret_cast<struct sockaddr_in *>(p->ifa_netmask)->sin_addr.s_addr);
                while (m & 0x80000000u) { ++prefix4; m <<= 1; }
            }
        } else if (p->ifa_addr->sa_family == AF_INET6) {
            const struct in6_addr *a6 = &reinterpret_cast<struct sockaddr_in6 *>(p->ifa_addr)->sin6_addr;
            if (IN6_IS_ADDR_LINKLOCAL(a6)) {
                hasV6Ll = 1;
            } else if (!IN6_IS_ADDR_LOOPBACK(a6) && !IN6_IS_ADDR_UNSPECIFIED(a6)) {
                hasV6Global = 1;
                if (p->ifa_netmask && p->ifa_netmask->sa_family == AF_INET6) {
                    prefix6 = countIpv6Prefix(&reinterpret_cast<struct sockaddr_in6 *>(p->ifa_netmask)->sin6_addr);
                }
            }
        }
    }
    freeifaddrs(list);
    logLine("cellulard: ifstate[%s] if=%s flags=0x%x v4=%d/%d v6_ll=%d v6_global=%d/%d",
            tag, ifname, flags, hasV4, prefix4, hasV6Ll, hasV6Global, prefix6);
    return wantGlobalV6 ? (hasV6Global != 0) : (hasV4 != 0);
}

/* Install bundled cellctl into /usr/local/bin and register /etc/paths.d/unixnu-cellular.
 * Non-fatal if either directory is read-only or unavailable on a given OS build. */
static void installCliToPath()
{
    static constexpr const char *kBundledCli = "/private/var/ngpu/bin/cellctl";
    static constexpr const char *kStdDir = "/usr/local/bin";
    static constexpr const char *kStdLink = "/usr/local/bin/cellctl";
    static constexpr const char *kPathsDir = "/etc/paths.d";
    static constexpr const char *kPathsFile = "/etc/paths.d/unixnu-cellular";
    static constexpr const char *kPathsContent = "/usr/local/bin\n";

    if (access(kBundledCli, X_OK) != 0) {
        logLine("cellulard: cli install skipped (%s missing errno=%d)", kBundledCli, errno);
        return;
    }

    int linkRc = 0, linkErr = 0;
    if (mkdir("/usr/local", 0755) != 0 && errno != EEXIST) {
        linkRc = -1; linkErr = errno;
    } else if (mkdir(kStdDir, 0755) != 0 && errno != EEXIST) {
        linkRc = -1; linkErr = errno;
    } else {
        char target[256]{};
        ssize_t tlen = readlink(kStdLink, target, sizeof(target) - 1);
        const bool match = (tlen > 0 && strcmp(target, kBundledCli) == 0);
        if (!match) {
            unlink(kStdLink);
            if (symlink(kBundledCli, kStdLink) != 0) {
                linkRc = -1; linkErr = errno;
            }
        }
    }

    int pathRc = 0, pathErr = 0;
    if (mkdir(kPathsDir, 0755) != 0 && errno != EEXIST) {
        pathRc = -1; pathErr = errno;
    } else {
        bool needWrite = true;
        int rfd = open(kPathsFile, O_RDONLY);
        if (rfd >= 0) {
            char cur[128]{};
            ssize_t rlen = read(rfd, cur, sizeof(cur) - 1);
            close(rfd);
            if (rlen > 0 && strcmp(cur, kPathsContent) == 0) needWrite = false;
        }
        if (needWrite) {
            const char *tmp = "/etc/paths.d/.unixnu-cellular.tmp";
            int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (wfd < 0) {
                pathRc = -1; pathErr = errno;
            } else {
                const size_t want = strlen(kPathsContent);
                const ssize_t wr = write(wfd, kPathsContent, want);
                const int werr = errno;
                close(wfd);
                if (wr != static_cast<ssize_t>(want)) {
                    pathRc = -1; pathErr = werr;
                    unlink(tmp);
                } else if (rename(tmp, kPathsFile) != 0) {
                    pathRc = -1; pathErr = errno;
                    unlink(tmp);
                }
            }
        }
    }
    logLine("cellulard: cli install link=%s (rc=%d err=%d) paths=%s (rc=%d err=%d)",
            kStdLink, linkRc, linkErr, kPathsFile, pathRc, pathErr);
}

static void logLine(const char *fmt, ...)
{
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = static_cast<size_t>(n);
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    fputs(buf, stderr);
    fputc('\n', stderr);
    fflush(stderr);
    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (cfd >= 0) {
        (void)write(cfd, buf, len);
        (void)write(cfd, "\n", 1);
        close(cfd);
    }
}

static constexpr uint32_t kPortUim = 0x4001u;
static constexpr uint32_t kPortDms = 0x4002u;
static constexpr uint32_t kPortNas = 0x4003u;
static constexpr uint32_t kPortWds = 0x4004u;
static constexpr uint32_t kPortWds6 = 0x4005u;

/* Standard QMI WDS GetCurrentSettings requested-settings bitmask (IPv4/IPv6/DNS/GW/MTU). */
static constexpr uint32_t kWdsSettingsMask = 0x0001e31fu;

struct DaemonOptions {
    bool statusOnly = false;
    bool once = false;
    bool enabled = true;
    bool hasEpType = false;
    bool hasIfaceId = false;
    bool hasMux = false;
    uint32_t epType = 0;
    uint32_t ifaceId = 0;
    uint32_t muxId = 0;
    char apn[101]{};
    char ifnameOverride[16]{};
    char statusPath[256]{"/var/run/cellulard.status"};
};

static void loadConfigFile(const char *path, DaemonOptions &opt)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *val = eq + 1;
        size_t vlen = strlen(val);
        while (vlen > 0 && (val[vlen - 1] == '\n' || val[vlen - 1] == '\r')) val[--vlen] = '\0';
        if (strcmp(line, "apn") == 0) {
            strlcpy(opt.apn, val, sizeof(opt.apn));
        } else if (strcmp(line, "ep-type") == 0 || strcmp(line, "ep_type") == 0) {
            opt.epType = static_cast<uint32_t>(strtoul(val, nullptr, 0));
            opt.hasEpType = true;
        } else if (strcmp(line, "iface-id") == 0 || strcmp(line, "iface_id") == 0) {
            opt.ifaceId = static_cast<uint32_t>(strtoul(val, nullptr, 0));
            opt.hasIfaceId = true;
        } else if (strcmp(line, "mux") == 0 || strcmp(line, "mux_id") == 0) {
            opt.muxId = static_cast<uint32_t>(strtoul(val, nullptr, 0));
            opt.hasMux = true;
        } else if (strcmp(line, "interface") == 0) {
            strlcpy(opt.ifnameOverride, val, sizeof(opt.ifnameOverride));
        } else if (strcmp(line, "enabled") == 0) {
            opt.enabled = (strcmp(val, "0") != 0 && strcasecmp(val, "false") != 0 && strcasecmp(val, "no") != 0);
        }
    }
    fclose(fp);
}

static bool parseArgs(int argc, char **argv, DaemonOptions &opt)
{
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--status") == 0) {
            opt.statusOnly = true;
        } else if (strcmp(argv[i], "--once") == 0) {
            opt.once = true;
        } else if (strcmp(argv[i], "--disable") == 0) {
            opt.enabled = false;
        } else if (strcmp(argv[i], "--apn") == 0 && i + 1 < argc) {
            strlcpy(opt.apn, argv[++i], sizeof(opt.apn));
        } else if (strcmp(argv[i], "--ep-type") == 0 && i + 1 < argc) {
            opt.epType = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            opt.hasEpType = true;
        } else if (strcmp(argv[i], "--iface-id") == 0 && i + 1 < argc) {
            opt.ifaceId = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            opt.hasIfaceId = true;
        } else if (strcmp(argv[i], "--mux") == 0 && i + 1 < argc) {
            opt.muxId = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
            opt.hasMux = true;
        } else if (strcmp(argv[i], "--interface") == 0 && i + 1 < argc) {
            strlcpy(opt.ifnameOverride, argv[++i], sizeof(opt.ifnameOverride));
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            loadConfigFile(argv[++i], opt);
        } else {
            fprintf(stderr, "Usage: cellulard [--status] [--once] [--apn APN] [--ep-type N] "
                            "[--iface-id N] [--mux N] [--interface IF] [--config FILE]\n");
            return false;
        }
    }
    return true;
}

static NSString *formatIPv4(uint32_t nbo)
{
    struct in_addr a{};
    a.s_addr = nbo;
    char buf[INET_ADDRSTRLEN]{};
    return inet_ntop(AF_INET, &a, buf, sizeof(buf)) ? @(buf) : nil;
}

static NSString *formatIPv6(const uint8_t bytes[16])
{
    bool nonzero = false;
    for (int i = 0; i < 16; ++i) {
        if (bytes[i] != 0) { nonzero = true; break; }
    }
    if (!nonzero) return nil;
    char buf[INET6_ADDRSTRLEN]{};
    return inet_ntop(AF_INET6, bytes, buf, sizeof(buf)) ? @(buf) : nil;
}

static void jsonEscapeC(const char *src, char *dst, size_t cap)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t out = 0;
    const unsigned char *p = reinterpret_cast<const unsigned char *>(src);
    while (*p && out + 2 < cap) {
        const unsigned char c = *p;
        if (c == '"' || c == '\\') {
            if (out + 3 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = static_cast<char>(c);
            ++p;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (out + 3 >= cap) break;
            dst[out++] = '\\';
            dst[out++] = (c == '\n') ? 'n' : (c == '\r' ? 'r' : 't');
            ++p;
        } else if (c < 0x20u || c == 0x7fu) {
            ++p;
        } else if (c < 0x80u) {
            dst[out++] = static_cast<char>(c);
            ++p;
        } else if ((c & 0xe0u) == 0xc0u && c >= 0xc2u && p[1] && (p[1] & 0xc0u) == 0x80u) {
            if (out + 3 >= cap) break;
            dst[out++] = static_cast<char>(p[0]);
            dst[out++] = static_cast<char>(p[1]);
            p += 2;
        } else if ((c & 0xf0u) == 0xe0u && p[1] && p[2] &&
                   (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u) {
            if (out + 4 >= cap) break;
            dst[out++] = static_cast<char>(p[0]);
            dst[out++] = static_cast<char>(p[1]);
            dst[out++] = static_cast<char>(p[2]);
            p += 3;
        } else if ((c & 0xf8u) == 0xf0u && c <= 0xf4u && p[1] && p[2] && p[3] &&
                   (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
            if (out + 5 >= cap) break;
            dst[out++] = static_cast<char>(p[0]);
            dst[out++] = static_cast<char>(p[1]);
            dst[out++] = static_cast<char>(p[2]);
            dst[out++] = static_cast<char>(p[3]);
            p += 4;
        } else {
            /* Drop stray non-UTF-8 byte so status JSON always stays valid UTF-8. */
            ++p;
        }
    }
    dst[out] = '\0';
}

static void writeStatusJson(const char *path, const char *phase,
                            const CellularStatusSnapshot &snap,
                            const CellularUimCardInfo &uim,
                            const CellularNasServingInfo &nas,
                            const CellularDeviceIds &ids,
                            const char *revision,
                            const char *msisdn,
                            const CellularSignalInfo &sig,
                            bool enabled,
                            const char *linkReason,
                            bool sessionPublished,
                            const CellularWdsSettings *wds = nullptr,
                            const char *ipv6State = "idle")
{
    NSString *ip4 = snap.ipv4_addr ? (formatIPv4(snap.ipv4_addr) ?: @"") : @"";
    NSString *gw4 = snap.ipv4_gw ? (formatIPv4(snap.ipv4_gw) ?: @"") : @"";
    char escRev[256], escImei[64], escImeisv[64], escMeid[64], escMsisdn[128], escOp[128];
    jsonEscapeC(revision, escRev, sizeof(escRev));
    jsonEscapeC(ids.imei, escImei, sizeof(escImei));
    jsonEscapeC(ids.imeisv, escImeisv, sizeof(escImeisv));
    jsonEscapeC(ids.meid, escMeid, sizeof(escMeid));
    jsonEscapeC(msisdn, escMsisdn, sizeof(escMsisdn));
    jsonEscapeC(nas.desc, escOp, sizeof(escOp));
    NSString *ip6 = (wds && wds->has_ipv6) ? (formatIPv6(wds->ipv6_addr) ?: @"") : @"";
    NSString *gw6 = (wds && wds->has_ipv6) ? (formatIPv6(wds->ipv6_gw) ?: @"") : @"";
    NSString *dns6_1 = (wds && wds->has_ipv6) ? (formatIPv6(wds->ipv6_dns1) ?: @"") : @"";
    NSString *dns6_2 = (wds && wds->has_ipv6) ? (formatIPv6(wds->ipv6_dns2) ?: @"") : @"";
    const unsigned int pfx6 = (wds && wds->has_ipv6) ? static_cast<unsigned int>(wds->ipv6_prefix_len) : 0u;
    const bool hasV6 = (wds && wds->has_ipv6) || (snap.has_ipv6 != 0u);
    char json[3072];
    const int n = snprintf(
        json, sizeof(json),
        "{\n"
        "  \"phase\": \"%s\",\n"
        "  \"enabled\": %s,\n"
        "  \"link_reason\": \"%s\",\n"        "  \"ifname\": \"%s\",\n"
        "  \"primary_rank\": \"%s\",\n"
        "  \"modem_powered\": %u,\n"
        "  \"modem_ready\": %u,\n"
        "  \"qrtr_up\": %u,\n"
        "  \"qrtr_services\": %u,\n"
        "  \"data_port_status\": %d,\n"
        "  \"wan_ready\": %u,\n"
        "  \"eth_link_up\": %u,\n"
        "  \"eth_mtu\": %u,\n"
        "  \"revision\": \"%s\",\n"
        "  \"imei\": \"%s\",\n"
        "  \"imeisv\": \"%s\",\n"
        "  \"meid\": \"%s\",\n"
        "  \"msisdn\": \"%s\",\n"
        "  \"sim_cards\": %u,\n"
        "  \"sim_state\": %u,\n"
        "  \"nas_reg_state\": %u,\n"
        "  \"nas_ps_attach\": %u,\n"
        "  \"nas_rat\": %u,\n"
        "  \"mcc\": %u,\n"
        "  \"mnc\": %u,\n"
        "  \"operator\": \"%s\",\n"
        "  \"lte_rssi_dbm\": %d,\n"
        "  \"lte_rsrp_dbm\": %d,\n"
        "  \"lte_rsrq_db\": %d,\n"
        "  \"lte_snr_tenth_db\": %d,\n"
        "  \"has_lte_signal\": %s,\n"
        "  \"nr5g_rsrp_dbm\": %d,\n"
        "  \"nr5g_rsrq_db\": %d,\n"
        "  \"nr5g_snr_tenth_db\": %d,\n"
        "  \"has_nr5g_signal\": %s,\n"
        "  \"ipv4_addr\": \"%s\",\n"
        "  \"ipv4_gw\": \"%s\",\n"
        "  \"has_ipv6\": %s,\n"
        "  \"ipv6_state\": \"%s\",\n"
        "  \"ipv6_addr\": \"%s\",\n"
        "  \"ipv6_prefix_len\": %u,\n"
        "  \"ipv6_gw\": \"%s\",\n"
        "  \"ipv6_dns1\": \"%s\",\n"
        "  \"ipv6_dns2\": \"%s\",\n"
        "  \"session_published\": %s,\n"
        "  \"eth_tx_packets\": %llu,\n"
        "  \"eth_rx_packets\": %llu,\n"
        "  \"eth_arp_replies\": %llu,\n"
        "  \"eth_nd_replies\": %llu\n"
        "}\n",
        phase, enabled ? "true" : "false", linkReason ? linkReason : "unplugged",
        snap.ifname, snap.prefer_wifi_primary ? "Last" : "Default",
        snap.modem_powered, snap.modem_ready, snap.qrtr_up, snap.qrtr_services,
        snap.data_port_status, snap.wan_ready, snap.eth_link_up, snap.eth_mtu,
        escRev, escImei, escImeisv, escMeid, escMsisdn,
        uim.num_cards, uim.first_card_state, nas.reg_state, nas.ps_attach, nas.primary_rat,
        nas.mcc, nas.mnc, escOp,
        static_cast<int>(sig.lte_rssi_dbm), static_cast<int>(sig.lte_rsrp_dbm),
        static_cast<int>(sig.lte_rsrq_db), static_cast<int>(sig.lte_snr_tenth_db),
        sig.has_lte ? "true" : "false",
        static_cast<int>(sig.nr5g_rsrp_dbm), static_cast<int>(sig.nr5g_rsrq_db),
        static_cast<int>(sig.nr5g_snr_tenth_db),
        sig.has_nr5g ? "true" : "false",
        [ip4 UTF8String], [gw4 UTF8String],
        hasV6 ? "true" : "false", ipv6State ? ipv6State : "idle",
        [ip6 UTF8String], pfx6, [gw6 UTF8String],
        [dns6_1 UTF8String], [dns6_2 UTF8String],
        sessionPublished ? "true" : "false",
        static_cast<unsigned long long>(snap.eth_tx_packets),
        static_cast<unsigned long long>(snap.eth_rx_packets),
        static_cast<unsigned long long>(snap.eth_arp_replies),
        static_cast<unsigned long long>(snap.eth_nd_replies));
    if (n <= 0) return;
    if (strcmp(path, "-") == 0) {
        fwrite(json, 1, static_cast<size_t>(n), stdout);
        fflush(stdout);
        return;
    }
    char tmp[280];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) {
        static int lastOpenErr = 0;
        if (errno != lastOpenErr) {
            lastOpenErr = errno;
            logLine("cellulard: status fopen %s failed errno=%d", tmp, errno);
        }
        return;
    }
    chmod(tmp, 0644);
    const size_t want = static_cast<size_t>(n);
    const size_t wrote = fwrite(json, 1, want, fp);
    fclose(fp);
    if (wrote != want) {
        unlink(tmp);
        return;
    }
    if (rename(tmp, path) != 0) {
        static int lastRenameErr = 0;
        if (errno != lastRenameErr) {
            lastRenameErr = errno;
            logLine("cellulard: status rename %s -> %s failed errno=%d", tmp, path, errno);
        }
        unlink(tmp);
    }
}

class ModemClient {
    io_connect_t conn_ = IO_OBJECT_NULL;
    uint16_t nextTxn_ = 1u;
    SCDynamicStoreRef store_ = nullptr;
    NSString *publishedIfname_ = nil;

    uint16_t allocTxn()
    {
        const uint16_t t = nextTxn_++;
        if (nextTxn_ == 0) nextTxn_ = 1u;
        return t ? t : 1u;
    }

public:
    ~ModemClient()
    {
        withdrawDynamicStore();
        close();
    }

    bool open()
    {
        if (conn_ != IO_OBJECT_NULL) return true;
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(CELLULAR_SERVICE_NAME));
        if (svc == IO_OBJECT_NULL) return false;
        const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn_);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS) {
            conn_ = IO_OBJECT_NULL;
            return false;
        }
        return true;
    }

    void close()
    {
        if (conn_ != IO_OBJECT_NULL) {
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
        }
    }

    bool getStatus(CellularStatusSnapshot &out)
    {
        if (conn_ == IO_OBJECT_NULL) return false;
        size_t sz = sizeof(out);
        memset(&out, 0, sizeof(out));
        return IOConnectCallStructMethod(conn_, kCellularSelGetStatus,
                                         nullptr, 0, &out, &sz) == KERN_SUCCESS &&
               sz == sizeof(out);
    }

    bool qrtrRegister(uint32_t localPort, uint32_t service, uint32_t instance)
    {
        uint64_t in[3] = {localPort, service, instance};
        return IOConnectCallScalarMethod(conn_, kCellularSelQrtrRegister,
                                         in, 3, nullptr, nullptr) == KERN_SUCCESS;
    }

    bool qrtrLookup(CellularQrtrServiceList &out)
    {
        size_t sz = sizeof(out);
        memset(&out, 0, sizeof(out));
        return IOConnectCallStructMethod(conn_, kCellularSelQrtrLookup,
                                         nullptr, 0, &out, &sz) == KERN_SUCCESS &&
               sz == sizeof(out);
    }

    bool qrtrSend(uint32_t localPort, uint32_t dstNode, uint32_t dstPort,
                  const uint8_t *data, size_t len, uint16_t &txnOut)
    {
        if (!data || !len || len > CELLULAR_QRTR_MAX_PACKET) return false;
        CellularQrtrSendReq req{};
        req.local_port = localPort;
        req.dst_node = dstNode;
        req.dst_port = dstPort;
        req.length = static_cast<uint32_t>(len);
        memcpy(req.data, data, len);
        txnOut = (len >= 3) ? static_cast<uint16_t>(data[1] | (data[2] << 8)) : 0;
        const kern_return_t kr = IOConnectCallStructMethod(conn_, kCellularSelQrtrSend,
                                                           &req, sizeof(req), nullptr, nullptr);
        if (kr != KERN_SUCCESS) {
            static kern_return_t lastKr = KERN_SUCCESS;
            if (kr != lastKr) {
                lastKr = kr;
                logLine("cellulard: qrtrSend failed port=0x%x dst=%u:%u len=%zu kr=0x%x",
                        localPort, dstNode, dstPort, len, kr);
            }
            return false;
        }
        return true;
    }

    bool qrtrPoll(CellularQrtrEvent &ev)
    {
        size_t sz = sizeof(ev);
        memset(&ev, 0, sizeof(ev));
        const kern_return_t kr = IOConnectCallStructMethod(conn_, kCellularSelQrtrPoll,
                                                           nullptr, 0, &ev, &sz);
        if (kr != KERN_SUCCESS || sz != sizeof(ev)) {
            static kern_return_t lastKr = KERN_SUCCESS;
            if (kr != lastKr) {
                lastKr = kr;
                logLine("cellulard: qrtrPoll failed kr=0x%x sz=%zu expected=%zu", kr, sz, sizeof(ev));
            }
            return false;
        }
        return true;
    }

    bool requestDataPort()
    {
        return IOConnectCallScalarMethod(conn_, kCellularSelRequestDataPort,
                                         nullptr, 0, nullptr, nullptr) == KERN_SUCCESS;
    }

    bool setLinkConfig(const CellularLinkConfig &cfg)
    {
        return IOConnectCallStructMethod(conn_, kCellularSelSetLinkConfig,
                                         &cfg, sizeof(cfg), nullptr, nullptr) == KERN_SUCCESS;
    }

    bool clearLink()
    {
        return IOConnectCallScalarMethod(conn_, kCellularSelClearLink,
                                         nullptr, 0, nullptr, nullptr) == KERN_SUCCESS;
    }

    uint16_t nextTxn() { return allocTxn(); }

    /* Publish SCDynamicStore session keys with PrimaryRank=Last (Wi-Fi en0 stays primary). */
    bool publishDynamicStore(NSString *ifname, const CellularWdsSettings &wds)
    {
        if (!ifname.length) return false;
        if (!store_) {
            NSDictionary *opts = @{(__bridge NSString *)kSCDynamicStoreUseSessionKeys: @YES};
            store_ = SCDynamicStoreCreateWithOptions(
                kCFAllocatorDefault, CFSTR("org.unixnu.cellulard"),
                (__bridge CFDictionaryRef)opts, nullptr, nullptr);
            if (!store_) return false;
        }
        NSString *sid = [NSString stringWithFormat:@"org.unixnu.cellular.%@", ifname];
        NSString *setupKey = [NSString stringWithFormat:@"Setup:/Network/Service/%@", sid];
        NSDictionary *setupDict = @{
            (__bridge NSString *)kSCPropUserDefinedName: @"Cellular Data",
            kCellularSCPrimaryRankKey: kCellularSCPrimaryRankLast,
        };
        SCDynamicStoreSetValue(store_, (__bridge CFStringRef)setupKey,
                               (__bridge CFDictionaryRef)setupDict);
        NSString *ifaceKey = [NSString stringWithFormat:@"Setup:/Network/Service/%@/Interface", sid];
        NSDictionary *ifaceDict = @{
            (__bridge NSString *)kSCPropNetInterfaceDeviceName: ifname,
            (__bridge NSString *)kSCPropNetInterfaceType: (__bridge NSString *)kSCValNetInterfaceTypeEthernet,
            (__bridge NSString *)kSCPropNetInterfaceHardware: (__bridge NSString *)kSCValNetInterfaceTypeEthernet,
        };
        SCDynamicStoreSetValue(store_, (__bridge CFStringRef)ifaceKey,
                               (__bridge CFDictionaryRef)ifaceDict);

        if (wds.has_ipv4) {
            NSString *ip4Str = formatIPv4(wds.ipv4_addr);
            NSString *maskStr = formatIPv4(wds.ipv4_mask ? wds.ipv4_mask : htonl(0xffffff00u));
            NSString *gwStr = formatIPv4(wds.ipv4_gw);
            if (ip4Str && maskStr) {
                NSMutableDictionary *ip4Dict = [NSMutableDictionary dictionaryWithDictionary:@{
                    (__bridge NSString *)kSCPropNetIPv4ConfigMethod: (__bridge NSString *)kSCValNetIPv4ConfigMethodManual,
                    (__bridge NSString *)kSCPropNetIPv4Addresses: @[ip4Str],
                    (__bridge NSString *)kSCPropNetIPv4SubnetMasks: @[maskStr],
                    kCellularSCPrimaryRankKey: kCellularSCPrimaryRankLast,
                }];
                if (gwStr) ip4Dict[(__bridge NSString *)kSCPropNetIPv4Router] = gwStr;
                NSString *stateKey4 = [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", sid];
                SCDynamicStoreSetValue(store_, (__bridge CFStringRef)stateKey4,
                                       (__bridge CFDictionaryRef)ip4Dict);
            }
        }

        if (wds.has_ipv6) {
            NSString *ip6Str = formatIPv6(wds.ipv6_addr);
            NSString *gw6Str = formatIPv6(wds.ipv6_gw);
            if (ip6Str) {
                NSMutableDictionary *ip6Dict = [NSMutableDictionary dictionaryWithDictionary:@{
                    (__bridge NSString *)kSCPropNetIPv6ConfigMethod: (__bridge NSString *)kSCValNetIPv6ConfigMethodManual,
                    (__bridge NSString *)kSCPropNetIPv6Addresses: @[ip6Str],
                    (__bridge NSString *)kSCPropNetIPv6PrefixLength: @[@(wds.ipv6_prefix_len ? wds.ipv6_prefix_len : 64)],
                    kCellularSCPrimaryRankKey: kCellularSCPrimaryRankLast,
                }];
                if (gw6Str) ip6Dict[(__bridge NSString *)kSCPropNetIPv6Router] = gw6Str;
                NSString *stateKey6 = [NSString stringWithFormat:@"State:/Network/Service/%@/IPv6", sid];
                SCDynamicStoreSetValue(store_, (__bridge CFStringRef)stateKey6,
                                       (__bridge CFDictionaryRef)ip6Dict);
            }
        }

        NSMutableArray *dnsServers = [NSMutableArray array];
        if (wds.ipv4_dns1) { NSString *s = formatIPv4(wds.ipv4_dns1); if (s) [dnsServers addObject:s]; }
        if (wds.ipv4_dns2) { NSString *s = formatIPv4(wds.ipv4_dns2); if (s) [dnsServers addObject:s]; }
        NSString *d61 = formatIPv6(wds.ipv6_dns1); if (d61) [dnsServers addObject:d61];
        NSString *d62 = formatIPv6(wds.ipv6_dns2); if (d62) [dnsServers addObject:d62];
        if (dnsServers.count > 0) {
            NSString *dnsKey = [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", sid];
            SCDynamicStoreSetValue(store_, (__bridge CFStringRef)dnsKey,
                                   (__bridge CFDictionaryRef)@{
                                       (__bridge NSString *)kSCPropNetDNSServerAddresses: dnsServers,
                                   });
        }
        publishedIfname_ = [ifname copy];
        return true;
    }

    bool publishServicePlaceholder(NSString *ifname)
    {
        if (!ifname.length) return false;
        if (!store_) {
            NSDictionary *opts = @{(__bridge NSString *)kSCDynamicStoreUseSessionKeys: @YES};
            store_ = SCDynamicStoreCreateWithOptions(
                kCFAllocatorDefault, CFSTR("org.unixnu.cellulard"),
                (__bridge CFDictionaryRef)opts, nullptr, nullptr);
            if (!store_) return false;
        }
        NSString *sid = [NSString stringWithFormat:@"org.unixnu.cellular.%@", ifname];
        NSDictionary *setupDict = @{
            (__bridge NSString *)kSCPropUserDefinedName: @"Cellular Data",
            kCellularSCPrimaryRankKey: kCellularSCPrimaryRankLast,
        };
        Boolean ok1 = SCDynamicStoreSetValue(store_, (__bridge CFStringRef)[NSString stringWithFormat:@"Setup:/Network/Service/%@", sid],
                                             (__bridge CFDictionaryRef)setupDict);
        NSDictionary *ifaceDict = @{
            (__bridge NSString *)kSCPropNetInterfaceDeviceName: ifname,
            (__bridge NSString *)kSCPropNetInterfaceType: (__bridge NSString *)kSCValNetInterfaceTypeEthernet,
            (__bridge NSString *)kSCPropNetInterfaceHardware: (__bridge NSString *)kSCValNetInterfaceTypeEthernet,
        };
        Boolean ok2 = SCDynamicStoreSetValue(store_, (__bridge CFStringRef)[NSString stringWithFormat:@"Setup:/Network/Service/%@/Interface", sid],
                                             (__bridge CFDictionaryRef)ifaceDict);
        for (NSString *key in @[
                 [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", sid],
                 [NSString stringWithFormat:@"State:/Network/Service/%@/IPv6", sid],
                 [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", sid]]) {
            SCDynamicStoreRemoveValue(store_, (__bridge CFStringRef)key);
        }
        publishedIfname_ = [ifname copy];
        return (ok1 && ok2) ? true : false;
    }

    void withdrawDynamicStore()
    {
        if (!store_ || !publishedIfname_.length) return;
        NSString *sid = [NSString stringWithFormat:@"org.unixnu.cellular.%@", publishedIfname_];
        for (NSString *key in @[
                 [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", sid],
                 [NSString stringWithFormat:@"State:/Network/Service/%@/IPv6", sid],
                 [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", sid],
                 [NSString stringWithFormat:@"Setup:/Network/Service/%@/Interface", sid],
                 [NSString stringWithFormat:@"Setup:/Network/Service/%@", sid]]) {
            SCDynamicStoreRemoveValue(store_, (__bridge CFStringRef)key);
        }
        publishedIfname_ = nil;
    }
};

enum class Phase {
    WaitService,
    WaitQrtr,
    QueryRevision,
    QueryIds,
    CheckSim,
    QueryMsisdn,
    QuerySignal,
    CheckMode,
    SetOnline,
    WaitNas,
    WaitDataPort,
    BindMux,
    SetIpFamily,
    StartNet,
    GetSettings,
    Connected,
    Failed,
};

static const char *phaseName(Phase p)
{
    switch (p) {
        case Phase::WaitService:  return "wait-service";
        case Phase::WaitQrtr:     return "wait-qrtr";
        case Phase::QueryRevision: return "query-revision";
        case Phase::QueryIds:      return "query-ids";
        case Phase::CheckSim:      return "check-sim";
        case Phase::QueryMsisdn:   return "query-msisdn";
        case Phase::QuerySignal:   return "query-signal";
        case Phase::CheckMode:    return "check-mode";
        case Phase::SetOnline:    return "set-online";
        case Phase::WaitNas:      return "wait-nas";
        case Phase::WaitDataPort: return "wait-data-port";
        case Phase::BindMux:      return "wds-bind-mux";
        case Phase::SetIpFamily:  return "wds-set-ip-family";
        case Phase::StartNet:     return "wds-start-net";
        case Phase::GetSettings:  return "wds-get-settings";
        case Phase::Connected:    return "connected";
        case Phase::Failed:       return "failed";
    }
    return "unknown";
}

static bool findService(const CellularQrtrServiceList &list, uint32_t svcId, CellularQrtrService &out)
{
    bool found = false;
    for (uint32_t i = 0; i < list.count; ++i) {
        if (list.entries[i].service == svcId) {
            if (!found || (list.entries[i].instance >> 8) < (out.instance >> 8)) {
                out = list.entries[i];
                found = true;
            }
        }
    }
    return found;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        DaemonOptions opt;
        if (!parseArgs(argc, argv, opt)) return 2;
        signal(SIGINT, handleSignal);
        signal(SIGTERM, handleSignal);

        ModemClient client;
        CellularStatusSnapshot snap{};
        CellularUimCardInfo uim{};
        CellularNasServingInfo nas{};
        CellularDeviceIds ids{};
        CellularSignalInfo sig{};
        char revision[128]{};
        char msisdn[64]{};
        CellularWdsSettings wds{};

        if (opt.statusOnly) {
            if (!client.open() || !client.getStatus(snap)) {
                writeStatusJson("-", "unavailable", snap, uim, nas, ids, revision, msisdn, sig, opt.enabled, "no-service", false);
                return 1;
            }
            writeStatusJson("-", snap.eth_link_up ? "connected" : "unplugged", snap, uim, nas, ids, revision, msisdn, sig, opt.enabled, snap.eth_link_up ? "active" : "unplugged", false);
            return 0;
        }

        Phase phase = Phase::WaitService;
        CellularQrtrService svcUim{}, svcDms{}, svcNas{}, svcWds{};
        bool portsRegistered = false;
        bool inFlight = false;
        uint64_t inFlightSince = 0;
        uint16_t pendingTxn = 0;
        uint16_t pendingMsg = 0;
        uint32_t pendingPort = 0;
        uint32_t onlineRetries = 0;
        uint32_t dataRetries = 0;
        uint32_t settingsRetries = 0;
        uint64_t connectedAtTick = 0;
        bool checkedIf2s = false, checkedIf6s = false;
        uint32_t lastNasSig = UINT32_MAX;
        uint32_t pdHandle = 0;
        bool hasPdHandle = false;
        bool dataPortRequested = false;
        bool sessionPublished = false;
        const char *linkReason = opt.enabled ? "unplugged" : "cellular-disabled";
        Phase lastLoggedPhase = Phase::Failed;
        const char *lastLoggedReason = nullptr;
        uint64_t lastUimSig = UINT64_MAX;
        bool linkAlreadyCleared = false;
        uint64_t nextRetryTick = 0;
        enum class V6State { Idle, BindMux, SetIpFamily, StartNet, GetSettings, Active, Unavailable };
        auto v6StateName = [](V6State s) -> const char * {
            switch (s) {
                case V6State::Idle:        return "idle";
                case V6State::BindMux:     return "bind-mux";
                case V6State::SetIpFamily: return "set-ip-family";
                case V6State::StartNet:    return "start-net";
                case V6State::GetSettings: return "get-settings";
                case V6State::Active:      return "active";
                case V6State::Unavailable: return "unavailable";
            }
            return "unknown";
        };
        V6State v6State = V6State::Idle;
        bool v6PortRegistered = false;
        bool v6InFlight = false;
        uint64_t v6InFlightSince = 0;
        uint64_t v6NextRetryTick = 0;
        uint16_t v6PendingTxn = 0;
        uint16_t v6PendingMsg = 0;
        uint32_t v6Retries = 0;
        uint32_t pdHandle6 = 0;
        bool hasPdHandle6 = false;
        uint64_t v6ConnectedAtTick = 0;
        bool checkedIfV6_2s = false, checkedIfV6_6s = false;
        uint64_t tick = 0;
        logLine("cellulard: started (enabled=%d apn=%s status=%s)",
                opt.enabled ? 1 : 0, opt.apn[0] ? opt.apn : "(default)", opt.statusPath);
        installCliToPath();

        auto resetSession = [&]() {
            if (sessionPublished) {
                client.withdrawDynamicStore();
                sessionPublished = false;
            }
            linkReason = opt.enabled ? "unplugged" : "cellular-disabled";
            client.clearLink();
            hasPdHandle = false;
            pdHandle = 0;
            hasPdHandle6 = false;
            pdHandle6 = 0;
            inFlight = false;
            v6InFlight = false;
            v6State = V6State::Idle;
            v6Retries = 0;
            v6NextRetryTick = 0;
            checkedIfV6_2s = false;
            checkedIfV6_6s = false;
            dataPortRequested = false;
            onlineRetries = 0;
            memset(&wds, 0, sizeof(wds));
        };

        while (!gStopRequested) {
            ++tick;
            if (phase == Phase::WaitService) {
                if (client.open() && client.getStatus(snap)) {
                    NSString *ifn = opt.ifnameOverride[0] ? @(opt.ifnameOverride) : @(snap.ifname);
                    client.clearLink();
                    bool placeholderOk = client.publishServicePlaceholder(ifn);
                    logLine("cellulard: opened CellularModemControl if=%s placeholder=%d (PrimaryRank=Last modem_ready=%u qrtr_up=%u)",
                            ifn ? [ifn UTF8String] : "", placeholderOk ? 1 : 0, snap.modem_ready, snap.qrtr_up);
                    if (!opt.enabled) {
                        linkReason = "cellular-disabled";
                        writeStatusJson(opt.statusPath, "disabled", snap, uim, nas, ids, revision, msisdn, sig, false, linkReason, false);
                        if (opt.once) break;
                        usleep(500000);
                        continue;
                    }
                    phase = Phase::WaitQrtr;
                } else {
                    writeStatusJson(opt.statusPath, phaseName(phase), snap, uim, nas, ids, revision, msisdn, sig, opt.enabled, "wait-service", false);
                    if (opt.once) return 1;
                    usleep(500000);
                    continue;
                }
            }

            if (!client.getStatus(snap)) {
                resetSession();
                client.close();
                phase = Phase::WaitService;
                continue;
            }

            /* Drain QRTR event ring */
            CellularQrtrEvent ev{};
            while (client.qrtrPoll(ev) && ev.kind != kCellularEventNone) {
                if (ev.kind == kCellularEventLinkDown) {
                    resetSession();
                    portsRegistered = false;
                    v6PortRegistered = false;
                    phase = Phase::WaitQrtr;
                    continue;
                }
                if (ev.kind != kCellularEventPacket || (!inFlight && !v6InFlight)) continue;
                CellularQmiMsg msg{};
                if (!cellular_qmi_parse(ev.data, ev.length, &msg)) continue;
                if (msg.type != CELLULAR_QMI_FLAG_RESPONSE) continue;

                if (v6InFlight && ev.local_port == kPortWds6 &&
                    msg.txn == v6PendingTxn && msg.msg_id == v6PendingMsg) {
                    v6InFlight = false;
                    const uint16_t qmiErr6 = cellular_qmi_result(&msg);
                    switch (v6State) {
                        case V6State::BindMux:
                            logLine("cellulard: WDS6 bind-mux qmi_err=%u attempt=%u", qmiErr6, v6Retries + 1u);
                            if (qmiErr6 == 0) {
                                v6Retries = 0;
                                v6State = V6State::SetIpFamily;
                            } else if (v6Retries < 2u) {
                                ++v6Retries;
                                v6NextRetryTick = tick + 30u;
                            } else {
                                v6State = V6State::Unavailable;
                            }
                            break;
                        case V6State::SetIpFamily:
                            logLine("cellulard: WDS6 set-ip-family(6) qmi_err=%u attempt=%u", qmiErr6, v6Retries + 1u);
                            if (qmiErr6 == 0) {
                                v6Retries = 0;
                                v6State = V6State::StartNet;
                            } else if (v6Retries < 2u) {
                                ++v6Retries;
                                v6NextRetryTick = tick + 30u;
                            } else {
                                v6State = V6State::Unavailable;
                            }
                            break;
                        case V6State::StartNet:
                            if (qmiErr6 == 0 && cellular_qmi_parse_wds_start(&msg, &pdHandle6)) {
                                logLine("cellulard: WDS6 start-net OK handle=0x%x", pdHandle6);
                                hasPdHandle6 = true;
                                v6Retries = 0;
                                v6State = V6State::GetSettings;
                            } else if (qmiErr6 == 26u) {
                                logLine("cellulard: WDS6 start-net NO_EFFECT (already active), querying settings");
                                v6Retries = 0;
                                v6State = V6State::GetSettings;
                            } else {
                                uint16_t t10len = 0, t11len = 0;
                                const uint8_t *t10 = cellular_qmi_find_tlv(&msg, 0x10u, &t10len);
                                const uint8_t *t11 = cellular_qmi_find_tlv(&msg, 0x11u, &t11len);
                                const uint16_t cer = (t10 && t10len >= 2) ? uint16_t(t10[0] | (t10[1] << 8)) : 0xffffu;
                                const uint16_t ver_t = (t11 && t11len >= 4) ? uint16_t(t11[0] | (t11[1] << 8)) : 0xffffu;
                                const uint16_t ver_c = (t11 && t11len >= 4) ? uint16_t(t11[2] | (t11[3] << 8)) : 0xffffu;
                                logLine("cellulard: WDS6 start-net qmi_err=%u cer=%u vtype=%u vcode=%u attempt=%u",
                                        qmiErr6, cer, ver_t, ver_c, v6Retries + 1u);
                                if (v6Retries < 1u) {
                                    ++v6Retries;
                                    v6NextRetryTick = tick + 40u;
                                } else {
                                    v6State = V6State::Unavailable;
                                }
                            }
                            break;
                        case V6State::GetSettings: {
                            CellularWdsSettings wds6{};
                            if (qmiErr6 == 0 && cellular_qmi_parse_wds_settings(&msg, &wds6) && wds6.has_ipv6) {
                                wds.has_ipv6 = true;
                                memcpy(wds.ipv6_addr, wds6.ipv6_addr, 16);
                                wds.ipv6_prefix_len = wds6.ipv6_prefix_len;
                                memcpy(wds.ipv6_gw, wds6.ipv6_gw, 16);
                                memcpy(wds.ipv6_dns1, wds6.ipv6_dns1, 16);
                                memcpy(wds.ipv6_dns2, wds6.ipv6_dns2, 16);
                                const uint32_t mux = opt.hasMux ? opt.muxId : (snap.default_mux_id ? snap.default_mux_id : 1u);
                                const uint32_t maxMtu = snap.max_mtu ? snap.max_mtu : CELLULAR_MAX_MTU;
                                uint32_t effMtu = (wds.mtu >= CELLULAR_MIN_MTU && wds.mtu <= maxMtu) ? wds.mtu : maxMtu;
                                if (wds6.mtu >= CELLULAR_MIN_MTU && wds6.mtu < effMtu) effMtu = wds6.mtu;
                                wds.mtu = effMtu;
                                CellularLinkConfig lc{};
                                lc.link_up = 1u;
                                lc.mux_id = mux;
                                lc.mtu = effMtu;
                                lc.has_ipv4 = wds.has_ipv4 ? 1u : 0u;
                                lc.ipv4_addr = wds.ipv4_addr;
                                lc.ipv4_mask = wds.ipv4_mask;
                                lc.ipv4_gw = wds.ipv4_gw;
                                lc.has_ipv6 = 1u;
                                memcpy(lc.ipv6_gw, wds.ipv6_gw, 16);
                                const bool linkOk = client.setLinkConfig(lc);
                                NSString *ifn = opt.ifnameOverride[0] ? @(opt.ifnameOverride) : @(snap.ifname);
                                if (linkOk) sessionPublished = client.publishDynamicStore(ifn, wds);
                                const bool hasGw6 = formatIPv6(wds.ipv6_gw) != nil;
                                const bool hasD61 = formatIPv6(wds.ipv6_dns1) != nil;
                                const bool hasD62 = formatIPv6(wds.ipv6_dns2) != nil;
                                logLine("cellulard: WDS6 connected if=%s mtu=%u prefix=%u gw6=%d dns6=%d/%d link=%d ds=%d",
                                        ifn ? [ifn UTF8String] : "", lc.mtu,
                                        static_cast<unsigned int>(wds.ipv6_prefix_len),
                                        hasGw6 ? 1 : 0, hasD61 ? 1 : 0, hasD62 ? 1 : 0,
                                        linkOk ? 1 : 0, sessionPublished ? 1 : 0);
                                v6ConnectedAtTick = tick;
                                checkedIfV6_2s = false;
                                checkedIfV6_6s = false;
                                v6State = linkOk ? V6State::Active : V6State::Unavailable;
                            } else {
                                logLine("cellulard: WDS6 get-settings qmi_err=%u has_v6=%d attempt=%u",
                                        qmiErr6, wds6.has_ipv6 ? 1 : 0, v6Retries + 1u);
                                if (qmiErr6 == 15u || ++v6Retries >= 3u) {
                                    v6State = V6State::Unavailable;
                                } else {
                                    v6NextRetryTick = tick + 20u;
                                }
                            }
                            break;
                        }
                        default:
                            break;
                    }
                    continue;
                }

                if (!inFlight ||
                    ev.local_port != pendingPort ||
                    msg.txn != pendingTxn ||
                    msg.msg_id != pendingMsg) {
                    continue;
                }
                inFlight = false;
                const uint16_t qmiErr = cellular_qmi_result(&msg);

                switch (phase) {
                    case Phase::QueryRevision:
                        if (qmiErr == 0) (void)cellular_qmi_parse_dms_revision(&msg, revision, sizeof(revision));
                        logLine("cellulard: DMS revision qmi_err=%u present=%d", qmiErr, revision[0] ? 1 : 0);
                        phase = Phase::QueryIds;
                        break;
                    case Phase::QueryIds:
                        if (qmiErr == 0) (void)cellular_qmi_parse_dms_ids(&msg, &ids);
                        phase = Phase::CheckSim;
                        break;
                    case Phase::CheckSim:
                        if (qmiErr == 0 && cellular_qmi_parse_uim_cards(&msg, &uim) &&
                            uim.num_cards > 0 && uim.present_slot != 0xffu) {
                            logLine("cellulard: UIM SIM present slot=%u cards=%u card0=%u/%u card1=%u/%u",
                                    uim.present_slot, uim.num_cards,
                                    uim.card_states[0], uim.card_errors[0],
                                    uim.card_states[1], uim.card_errors[1]);
                            linkReason = "sim-present";
                            phase = Phase::QueryMsisdn;
                        } else {
                            const uint64_t uimSig = (uint64_t(qmiErr) << 40) |
                                (uint64_t(uim.num_cards) << 32) |
                                (uint64_t(uim.card_states[0]) << 24) |
                                (uint64_t(uim.card_errors[0]) << 16) |
                                (uint64_t(uim.card_states[1]) << 8) |
                                uint64_t(uim.card_errors[1]);
                            if (uimSig != lastUimSig) {
                                lastUimSig = uimSig;
                                logLine("cellulard: UIM no-sim qmi_err=%u cards=%u card0=%u/%u card1=%u/%u",
                                        qmiErr, uim.num_cards,
                                        uim.card_states[0], uim.card_errors[0],
                                        uim.card_states[1], uim.card_errors[1]);
                            }
                            linkReason = "no-sim";
                            if (!linkAlreadyCleared || snap.eth_link_up) {
                                client.clearLink();
                                client.publishServicePlaceholder(opt.ifnameOverride[0] ? @(opt.ifnameOverride) : @(snap.ifname));
                                linkAlreadyCleared = true;
                            }
                            nextRetryTick = tick + 50;
                        }
                        break;
                    case Phase::QueryMsisdn:
                        if (qmiErr == 0) (void)cellular_qmi_parse_dms_msisdn(&msg, msisdn, sizeof(msisdn));
                        phase = Phase::QuerySignal;
                        break;
                    case Phase::QuerySignal:
                        if (qmiErr == 0) (void)cellular_qmi_parse_nas_signal_info(&msg, &sig);
                        phase = Phase::CheckMode;
                        break;
                    case Phase::CheckMode: {
                        uint8_t mode = 0xffu;
                        if (qmiErr == 0 && cellular_qmi_parse_dms_mode(&msg, &mode)) {
                            logLine("cellulard: DMS mode=%u", mode);
                            if (mode != 0u) {
                                linkReason = "radio-off";
                                if (!linkAlreadyCleared || snap.eth_link_up) {
                                    client.clearLink();
                                    client.publishServicePlaceholder(opt.ifnameOverride[0] ? @(opt.ifnameOverride) : @(snap.ifname));
                                    linkAlreadyCleared = true;
                                }
                            }
                            phase = (mode == 0u) ? Phase::WaitNas : Phase::SetOnline;
                        } else {
                            logLine("cellulard: DMS mode query qmi_err=%u", qmiErr);
                            nextRetryTick = tick + 20;
                        }
                        break;
                    }
                    case Phase::SetOnline:
                        logLine("cellulard: DMS set-online qmi_err=%u attempt=%u", qmiErr, onlineRetries + 1u);
                        if (qmiErr == 0) {
                            phase = Phase::WaitNas;
                        } else if (qmiErr == CELLULAR_QMI_DMS_ERR_NOT_READY && onlineRetries < 3u) {
                            ++onlineRetries;
                            nextRetryTick = tick + 10;
                        } else {
                            linkReason = "radio-error";
                            phase = Phase::Failed;
                        }
                        break;
                    case Phase::WaitNas:
                        if (qmiErr == 0 && cellular_qmi_parse_nas_serving(&msg, &nas) &&
                            nas.reg_state == 1u && nas.ps_attach == 1u) {
                            logLine("cellulard: NAS registered rat=%u mcc=%u mnc=%u cs=%u ps=%u",
                                    nas.primary_rat, nas.mcc, nas.mnc, nas.cs_attach, nas.ps_attach);
                            phase = Phase::WaitDataPort;
                        } else {
                            const uint32_t ns = (uint32_t(qmiErr) << 16) | (uint32_t(nas.reg_state) << 8) | uint32_t(nas.ps_attach);
                            if (ns != lastNasSig) {
                                lastNasSig = ns;
                                logLine("cellulard: NAS waiting qmi_err=%u reg=%u cs=%u ps=%u rat=%u",
                                        qmiErr, nas.reg_state, nas.cs_attach, nas.ps_attach, nas.primary_rat);
                            }
                            linkReason = "searching";
                            if (!linkAlreadyCleared || snap.eth_link_up) {
                                client.clearLink();
                                linkAlreadyCleared = true;
                            }
                            nextRetryTick = tick + 20;
                        }
                        break;
                    case Phase::BindMux:
                        logLine("cellulard: WDS bind-mux qmi_err=%u attempt=%u", qmiErr, dataRetries + 1u);
                        if (qmiErr == 0) {
                            dataRetries = 0;
                            phase = Phase::SetIpFamily;
                        } else if (dataRetries < 3u) {
                            ++dataRetries;
                            nextRetryTick = tick + 30;
                        } else {
                            linkReason = "bind-mux-error";
                            phase = Phase::Failed;
                        }
                        break;
                    case Phase::SetIpFamily:
                        logLine("cellulard: WDS set-ip-family qmi_err=%u", qmiErr);
                        if (qmiErr == 0) {
                            dataRetries = 0;
                            phase = Phase::StartNet;
                        } else if (dataRetries < 3u) {
                            ++dataRetries;
                            nextRetryTick = tick + 30;
                        } else {
                            linkReason = "ip-family-error";
                            phase = Phase::Failed;
                        }
                        break;
                    case Phase::StartNet:
                        if (qmiErr == 0 && cellular_qmi_parse_wds_start(&msg, &pdHandle)) {
                            logLine("cellulard: WDS start-net OK handle=0x%x", pdHandle);
                            hasPdHandle = true;
                            dataRetries = 0;
                            settingsRetries = 0;
                            phase = Phase::GetSettings;
                        } else if (qmiErr == 26u) {
                            /* QMI_ERR_NO_EFFECT: PDN session already active on this WDS handle. */
                            logLine("cellulard: WDS start-net NO_EFFECT (already active), querying settings");
                            dataRetries = 0;
                            settingsRetries = 0;
                            phase = Phase::GetSettings;
                        } else {
                            uint16_t t10len = 0, t11len = 0;
                            const uint8_t *t10 = cellular_qmi_find_tlv(&msg, 0x10u, &t10len);
                            const uint8_t *t11 = cellular_qmi_find_tlv(&msg, 0x11u, &t11len);
                            const uint16_t cer = (t10 && t10len >= 2) ? uint16_t(t10[0] | (t10[1] << 8)) : 0xffffu;
                            const uint16_t ver_t = (t11 && t11len >= 4) ? uint16_t(t11[0] | (t11[1] << 8)) : 0xffffu;
                            const uint16_t ver_c = (t11 && t11len >= 4) ? uint16_t(t11[2] | (t11[3] << 8)) : 0xffffu;
                            logLine("cellulard: WDS start-net qmi_err=%u cer=%u vtype=%u vcode=%u",
                                    qmiErr, cer, ver_t, ver_c);
                            linkReason = "start-net-retry";
                            nextRetryTick = tick + 30;
                        }
                        break;
                    case Phase::GetSettings:
                        if (qmiErr == 0 && cellular_qmi_parse_wds_settings(&msg, &wds)) {
                            const uint32_t mux = opt.hasMux ? opt.muxId : (snap.default_mux_id ? snap.default_mux_id : 1u);
                            const uint32_t maxMtu = snap.max_mtu ? snap.max_mtu : CELLULAR_MAX_MTU;
                            CellularLinkConfig lc{};
                            lc.link_up = 1u;
                            lc.mux_id = mux;
                            lc.mtu = (wds.mtu >= CELLULAR_MIN_MTU && wds.mtu <= maxMtu) ? wds.mtu : maxMtu;
                            lc.has_ipv4 = wds.has_ipv4 ? 1u : 0u;
                            lc.ipv4_addr = wds.ipv4_addr;
                            lc.ipv4_mask = wds.ipv4_mask;
                            lc.ipv4_gw = wds.ipv4_gw;
                            lc.has_ipv6 = wds.has_ipv6 ? 1u : 0u;
                            memcpy(lc.ipv6_gw, wds.ipv6_gw, 16);
                            if (client.setLinkConfig(lc)) {
                                NSString *ifn = opt.ifnameOverride[0] ? @(opt.ifnameOverride) : @(snap.ifname);
                                sessionPublished = client.publishDynamicStore(ifn, wds);
                                logLine("cellulard: WDS connected if=%s mtu=%u ipv4=%d ipv6=%d dns4=%d/%d ds=%d",
                                        ifn ? [ifn UTF8String] : "", lc.mtu,
                                        lc.has_ipv4, lc.has_ipv6,
                                        wds.ipv4_dns1 ? 1 : 0, wds.ipv4_dns2 ? 1 : 0,
                                        sessionPublished ? 1 : 0);
                                linkAlreadyCleared = false;
                                linkReason = "active";
                                connectedAtTick = tick;
                                checkedIf2s = false;
                                checkedIf6s = false;
                                if (!wds.has_ipv6) {
                                    v6State = V6State::BindMux;
                                    v6Retries = 0;
                                    v6NextRetryTick = tick + 5u;
                                } else {
                                    v6State = V6State::Active;
                                }
                                phase = Phase::Connected;
                            } else {
                                logLine("cellulard: setLinkConfig failed");
                                linkReason = "link-config-error";
                                phase = Phase::Failed;
                            }
                        } else {
                            logLine("cellulard: WDS get-settings qmi_err=%u attempt=%u", qmiErr, settingsRetries + 1u);
                            if (qmiErr == 15u || ++settingsRetries >= 3u) {
                                /* QMI_ERR_OUT_OF_CALL (15) or repeated failure: restart PDN setup. */
                                settingsRetries = 0;
                                hasPdHandle = false;
                                phase = Phase::StartNet;
                            }
                            nextRetryTick = tick + 20;
                        }
                        break;
                    default:
                        if (phase == Phase::Connected && msg.msg_id == CELLULAR_QMI_NAS_GET_SIG_INFO && qmiErr == 0) {
                            (void)cellular_qmi_parse_nas_signal_info(&msg, &sig);
                        }
                        break;
                }
            }

            const uint64_t timeoutTicks = (phase == Phase::StartNet) ? 300u : 50u;
            if (inFlight && (tick - inFlightSince) >= timeoutTicks) {
                logLine("cellulard: QMI timeout phase=%s port=0x%x msg=0x%x txn=%u",
                        phaseName(phase), pendingPort, pendingMsg, pendingTxn);
                inFlight = false;
                nextRetryTick = tick + 10u;
            }
            const uint64_t v6TimeoutTicks = (v6State == V6State::StartNet) ? 300u : 50u;
            if (v6InFlight && (tick - v6InFlightSince) >= v6TimeoutTicks) {
                logLine("cellulard: WDS6 timeout state=%s msg=0x%x txn=%u attempt=%u",
                        v6StateName(v6State), v6PendingMsg, v6PendingTxn, v6Retries + 1u);
                v6InFlight = false;
                if (++v6Retries >= 2u) {
                    v6State = V6State::Unavailable;
                } else {
                    v6NextRetryTick = tick + 20u;
                }
            }

            if (tick >= nextRetryTick && !inFlight) {
                uint8_t buf[256];
                size_t len = 0;
                uint16_t txn = client.nextTxn();
                switch (phase) {
                    case Phase::WaitQrtr:
                        if (!snap.modem_ready || !snap.qrtr_up) {
                            linkReason = !snap.modem_ready ? "no-modem" : "qrtr-down";
                        } else {
                            CellularQrtrServiceList list{};
                            if (client.qrtrLookup(list) &&
                                findService(list, CELLULAR_QMI_SVC_UIM, svcUim) &&
                                findService(list, CELLULAR_QMI_SVC_DMS, svcDms) &&
                                findService(list, CELLULAR_QMI_SVC_NAS, svcNas) &&
                                findService(list, CELLULAR_QMI_SVC_WDS, svcWds)) {
                                if (!portsRegistered) {
                                    portsRegistered =
                                        client.qrtrRegister(kPortUim, CELLULAR_QMI_SVC_UIM, svcUim.instance) &&
                                        client.qrtrRegister(kPortDms, CELLULAR_QMI_SVC_DMS, svcDms.instance) &&
                                        client.qrtrRegister(kPortNas, CELLULAR_QMI_SVC_NAS, svcNas.instance) &&
                                        client.qrtrRegister(kPortWds, CELLULAR_QMI_SVC_WDS, svcWds.instance);
                                }
                                if (portsRegistered) phase = Phase::QueryRevision;
                            } else {
                                linkReason = "qrtr-pending";
                            }
                        }
                        break;
                    case Phase::QueryRevision:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_DMS_GET_REVISION);
                        if (len && client.qrtrSend(kPortDms, svcDms.node, svcDms.port, buf, len, pendingTxn)) {
                            pendingPort = kPortDms; pendingMsg = CELLULAR_QMI_DMS_GET_REVISION; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::QueryIds:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_DMS_GET_IDS);
                        if (len && client.qrtrSend(kPortDms, svcDms.node, svcDms.port, buf, len, pendingTxn)) {
                            pendingPort = kPortDms; pendingMsg = CELLULAR_QMI_DMS_GET_IDS; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::CheckSim:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_UIM_GET_CARD_STAT);
                        if (len && client.qrtrSend(kPortUim, svcUim.node, svcUim.port, buf, len, pendingTxn)) {
                            pendingPort = kPortUim; pendingMsg = CELLULAR_QMI_UIM_GET_CARD_STAT; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::QueryMsisdn:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_DMS_GET_MSISDN);
                        if (len && client.qrtrSend(kPortDms, svcDms.node, svcDms.port, buf, len, pendingTxn)) {
                            pendingPort = kPortDms; pendingMsg = CELLULAR_QMI_DMS_GET_MSISDN; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::QuerySignal:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_NAS_GET_SIG_INFO);
                        if (len && client.qrtrSend(kPortNas, svcNas.node, svcNas.port, buf, len, pendingTxn)) {
                            pendingPort = kPortNas; pendingMsg = CELLULAR_QMI_NAS_GET_SIG_INFO; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::CheckMode:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_DMS_GET_OPER_MODE);
                        if (len && client.qrtrSend(kPortDms, svcDms.node, svcDms.port, buf, len, pendingTxn)) {
                            pendingPort = kPortDms; pendingMsg = CELLULAR_QMI_DMS_GET_OPER_MODE; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::SetOnline:
                        len = cellular_qmi_build_dms_set_mode(buf, sizeof(buf), txn, 0u);
                        if (len && client.qrtrSend(kPortDms, svcDms.node, svcDms.port, buf, len, pendingTxn)) {
                            pendingPort = kPortDms; pendingMsg = CELLULAR_QMI_DMS_SET_OPER_MODE; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::WaitNas:
                        len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_NAS_GET_SERV_SYS);
                        if (len && client.qrtrSend(kPortNas, svcNas.node, svcNas.port, buf, len, pendingTxn)) {
                            pendingPort = kPortNas; pendingMsg = CELLULAR_QMI_NAS_GET_SERV_SYS; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::WaitDataPort:
                        if (!dataPortRequested) {
                            dataPortRequested = client.requestDataPort();
                        }
                        if (snap.data_port_status == 0 && snap.wan_ready) {
                            phase = Phase::BindMux;
                        } else if (snap.data_port_status != 0 && snap.data_port_status != EAGAIN) {
                            phase = Phase::Failed;
                        }
                        break;
                    case Phase::BindMux: {
                        const uint32_t epType = opt.hasEpType ? opt.epType : snap.ep_type;
                        const uint32_t ifaceId = opt.hasIfaceId ? opt.ifaceId : snap.wan_tx_ep;
                        const uint8_t mux = static_cast<uint8_t>(opt.hasMux ? opt.muxId : (snap.default_mux_id ? snap.default_mux_id : 1u));
                        logLine("cellulard: sending WDS bind-mux ep_type=%u iface_id=%u mux=%u", epType, ifaceId, mux);
                        len = cellular_qmi_build_wds_bind_mux(buf, sizeof(buf), txn, epType, ifaceId, mux);
                        if (len && client.qrtrSend(kPortWds, svcWds.node, svcWds.port, buf, len, pendingTxn)) {
                            pendingPort = kPortWds; pendingMsg = CELLULAR_QMI_WDS_BIND_MUX_PORT; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    }
                    case Phase::SetIpFamily:
                        len = cellular_qmi_build_wds_set_ip_family(buf, sizeof(buf), txn, 4u);
                        if (len && client.qrtrSend(kPortWds, svcWds.node, svcWds.port, buf, len, pendingTxn)) {
                            pendingPort = kPortWds; pendingMsg = CELLULAR_QMI_WDS_SET_IP_FAMILY; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::StartNet:
                        len = cellular_qmi_build_wds_start_net(buf, sizeof(buf), txn, opt.apn, 4u);
                        if (len && client.qrtrSend(kPortWds, svcWds.node, svcWds.port, buf, len, pendingTxn)) {
                            pendingPort = kPortWds; pendingMsg = CELLULAR_QMI_WDS_START_NET; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::GetSettings:
                        len = cellular_qmi_build_wds_get_settings(buf, sizeof(buf), txn, kWdsSettingsMask);
                        if (len && client.qrtrSend(kPortWds, svcWds.node, svcWds.port, buf, len, pendingTxn)) {
                            pendingPort = kPortWds; pendingMsg = CELLULAR_QMI_WDS_GET_SETTINGS; inFlight = true; inFlightSince = tick;
                        }
                        break;
                    case Phase::Connected: {
                        const char *ifnC = opt.ifnameOverride[0] ? opt.ifnameOverride : snap.ifname;
                        if (!checkedIf2s && (tick - connectedAtTick) >= 20u) {
                            checkedIf2s = true;
                            if (logIfState(ifnC, "v4-2s", false)) checkedIf6s = true;
                        } else if (!checkedIf6s && (tick - connectedAtTick) >= 60u) {
                            checkedIf6s = true;
                            (void)logIfState(ifnC, "v4-6s", false);
                        }
                        if (v6State == V6State::Active) {
                            if (!checkedIfV6_2s && (tick - v6ConnectedAtTick) >= 20u) {
                                checkedIfV6_2s = true;
                                if (logIfState(ifnC, "v6-2s", true)) checkedIfV6_6s = true;
                            } else if (!checkedIfV6_6s && (tick - v6ConnectedAtTick) >= 60u) {
                                checkedIfV6_6s = true;
                                (void)logIfState(ifnC, "v6-6s", true);
                            }
                        }
                        if (!snap.wan_ready || !snap.qrtr_up) {
                            resetSession();
                            phase = Phase::WaitQrtr;
                        } else if ((tick % 50u) == 0u) {
                            len = cellular_qmi_build_empty_req(buf, sizeof(buf), txn, CELLULAR_QMI_NAS_GET_SIG_INFO);
                            if (len && client.qrtrSend(kPortNas, svcNas.node, svcNas.port, buf, len, pendingTxn)) {
                                pendingPort = kPortNas; pendingMsg = CELLULAR_QMI_NAS_GET_SIG_INFO; inFlight = true; inFlightSince = tick;
                            }
                        }
                        break;
                    }
                    case Phase::Failed:
                    default:
                        break;
                }
            }

            if (phase == Phase::Connected && !v6InFlight && tick >= v6NextRetryTick &&
                v6State != V6State::Idle && v6State != V6State::Active && v6State != V6State::Unavailable) {
                uint8_t buf6[256];
                size_t len6 = 0;
                uint16_t txn6 = client.nextTxn();
                if (!v6PortRegistered) {
                    v6PortRegistered = client.qrtrRegister(kPortWds6, CELLULAR_QMI_SVC_WDS, svcWds.instance);
                }
                if (v6PortRegistered) {
                    switch (v6State) {
                        case V6State::BindMux: {
                            const uint32_t epType = opt.hasEpType ? opt.epType : snap.ep_type;
                            const uint32_t ifaceId = opt.hasIfaceId ? opt.ifaceId : snap.wan_tx_ep;
                            const uint8_t mux = static_cast<uint8_t>(opt.hasMux ? opt.muxId : (snap.default_mux_id ? snap.default_mux_id : 1u));
                            logLine("cellulard: sending WDS6 bind-mux ep_type=%u iface_id=%u mux=%u", epType, ifaceId, mux);
                            len6 = cellular_qmi_build_wds_bind_mux(buf6, sizeof(buf6), txn6, epType, ifaceId, mux);
                            if (len6 && client.qrtrSend(kPortWds6, svcWds.node, svcWds.port, buf6, len6, v6PendingTxn)) {
                                v6PendingMsg = CELLULAR_QMI_WDS_BIND_MUX_PORT; v6InFlight = true; v6InFlightSince = tick;
                            }
                            break;
                        }
                        case V6State::SetIpFamily:
                            len6 = cellular_qmi_build_wds_set_ip_family(buf6, sizeof(buf6), txn6, 6u);
                            if (len6 && client.qrtrSend(kPortWds6, svcWds.node, svcWds.port, buf6, len6, v6PendingTxn)) {
                                v6PendingMsg = CELLULAR_QMI_WDS_SET_IP_FAMILY; v6InFlight = true; v6InFlightSince = tick;
                            }
                            break;
                        case V6State::StartNet:
                            len6 = cellular_qmi_build_wds_start_net(buf6, sizeof(buf6), txn6, opt.apn, 6u);
                            if (len6 && client.qrtrSend(kPortWds6, svcWds.node, svcWds.port, buf6, len6, v6PendingTxn)) {
                                v6PendingMsg = CELLULAR_QMI_WDS_START_NET; v6InFlight = true; v6InFlightSince = tick;
                            }
                            break;
                        case V6State::GetSettings:
                            len6 = cellular_qmi_build_wds_get_settings(buf6, sizeof(buf6), txn6, kWdsSettingsMask);
                            if (len6 && client.qrtrSend(kPortWds6, svcWds.node, svcWds.port, buf6, len6, v6PendingTxn)) {
                                v6PendingMsg = CELLULAR_QMI_WDS_GET_SETTINGS; v6InFlight = true; v6InFlightSince = tick;
                            }
                            break;
                        default:
                            break;
                    }
                } else {
                    logLine("cellulard: WDS6 port 0x%x register failed", kPortWds6);
                    v6State = V6State::Unavailable;
                }
            }

            if (phase != lastLoggedPhase || lastLoggedReason == nullptr || strcmp(linkReason, lastLoggedReason) != 0) {
                lastLoggedPhase = phase;
                lastLoggedReason = linkReason;
                logLine("cellulard: phase=%s link_reason=%s modem_ready=%u qrtr_up=%u wan_ready=%u eth_up=%u",
                        phaseName(phase), linkReason, snap.modem_ready, snap.qrtr_up, snap.wan_ready, snap.eth_link_up);
            }
            if ((tick % 10u) == 1u || opt.once) {
                writeStatusJson(opt.statusPath, phaseName(phase), snap, uim, nas, ids, revision, msisdn, sig, opt.enabled, linkReason, sessionPublished, &wds, v6StateName(v6State));
            }
            if (opt.once) break;
            usleep(100000);
        }

        if (hasPdHandle6) {
            uint8_t stopBuf[32];
            uint16_t dummyTxn = 0;
            const size_t slen = cellular_qmi_build_wds_stop_net(stopBuf, sizeof(stopBuf),
                                                                client.nextTxn(), pdHandle6);
            if (slen) client.qrtrSend(kPortWds6, svcWds.node, svcWds.port, stopBuf, slen, dummyTxn);
        }
        if (hasPdHandle) {
            uint8_t stopBuf[32];
            uint16_t dummyTxn = 0;
            const size_t slen = cellular_qmi_build_wds_stop_net(stopBuf, sizeof(stopBuf),
                                                                client.nextTxn(), pdHandle);
            if (slen) client.qrtrSend(kPortWds, svcWds.node, svcWds.port, stopBuf, slen, dummyTxn);
        }
        resetSession();
        writeStatusJson(opt.statusPath, "stopped", snap, uim, nas, ids, revision, msisdn, sig, opt.enabled, "stopped", false);
        return 0;
    }
}
