# UniXNU-Cellular

UniXNU macOS 的通用蜂窝网卡协议栈（与具体机型/SoC 解耦），将支持 raw-IP/QMI 的基带以**次级以太网接口**接入 macOS（默认 `PrimaryRank = Last`，Wi-Fi 始终优先；无 SIM 卡、射频关闭或关闭蜂窝数据时保持网线未插入状态）。

本仓库**仅包含通用代码**，不包含任何版级适配代码、SoC MMIO 地址、高通固件、EFS/NV 分区或个人设备信息（IMEI/MSISDN/IMSI/ICCID 等）。

## 目录结构

| 目录 | 说明 |
| --- | --- |
| `kernel/` | 通用内核网卡层与协议编解码：`CellularBoard.h`（版级抽象接口）、`CellularModemAbi.h`（内核/用户态 ABI）、`CellularEthShim.{h,c}`（L3 raw-IP ↔ L2 Ethernet、ARP 与 ICMPv6 ND 应答）、`CellularQmi.{h,c}`（纯 C11 QMI TLV 编解码，含双卡 UIM 与 GSM-7/UTF-8 PLMN 解析）、`CellularMacEthernet.cpp`（macOS `IOEthernetController` / `IOEthernetInterface` / `IOUserClient`）。 |
| `daemon/` | 通用用户态守护进程 `cellulard.mm` 及 `org.unixnu.cellulard.plist`。驱动 `UIM → DMS → NAS → DPM/WDA → WDS`，支持 **IPv4 + IPv6 双栈拨号**（独立 QRTR 端口 `0x4004` / `0x4005`），通过 `SCDynamicStore` 发布网络配置（`PrimaryRank = Last`），并写入 UTF-8 JSON 状态文件 `/var/run/cellulard.status`。 |
| `cli/` | 零依赖独立 Rust 命令行工具 `cellctl`（详见 [cli/README.md](cli/README.md)），支持 `status`、`query`（直连 `CellularModemControl`）与 `decode-qmi`。 |
| `tests/` | 纯 C11 宿主机单元测试（`test_cellular_host.c`，支持 `-Wall -Wextra -Werror -fsanitize=address,undefined`）。 |

## 与版级适配代码的边界

本仓库不直接访问任何基带寄存器、SMMU、DMA 环或固件文件。机型仓库需自行实现 `kernel/CellularBoard.h` 定义的两个结构并传入 `cellular_macos_start()`：

- `CellularBoardConfig`：板名、`prefer_wifi_primary`、`max_mtu`、`default_mux_id`、`ep_type`、`wan_tx_ep`、`wan_rx_ep`、`mac_role_tag`。
- `CellularModemOps`：电源/就绪状态、QRTR 服务查询/注册/发送、数据端口请求、WAN raw-IP 发送与 RX/QRTR 回调注册。

## 作为子模块接入机型仓库

```sh
git submodule add https://github.com/Chengdong-Yu/UniXNU-Cellular.git cellular
```

构建脚本直接引用 `cellular/kernel/`（编入内核归档）与 `cellular/daemon/`（编译为 macOS `cellulard`），如需捆绑 CLI 工具则交叉编译 `cellular/cli/`（`aarch64-apple-darwin`）并与 `cellulard` 一并签名加入 addon 及 trust bundle。

## 构建与测试

### C11 宿主机测试（ASan/UBSan）
```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O1 -g \
  -I kernel tests/test_cellular_host.c kernel/CellularEthShim.c kernel/CellularQmi.c \
  -o /tmp/test_cellular_host
/tmp/test_cellular_host
```

### Rust CLI 测试与编译
```sh
cd cli
cargo test
cargo build --release
```
macOS 交叉编译及使用说明见 [cli/README.md](cli/README.md)。

## 隐私与固件说明

- 仓库内不包含任何专有固件（如 `modem.mbn`、`ipa_fws.mbn`）、分区镜像（`modemst1`/`modemst2`/`fsg`/`fsc`）或真实设备标识；测试文件中的号码/标识均为占位测试向量。
- 日志与状态文件不应提交至版本库。

## 许可证

本项目采用 [GNU Affero General Public License v3.0 (`AGPL-3.0-only`)](LICENSE) 许可证。任何分发、修改或基于本项目的网络服务均须遵守 AGPLv3 开源义务。
