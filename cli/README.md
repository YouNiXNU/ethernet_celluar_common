# cellctl 使用说明

`cellctl` 是零第三方依赖的独立 Rust 命令行工具，用于读取蜂窝基带状态信息（包括基带固件版本、IMEI、IMEISV、MEID、手机号 MSISDN、SIM 卡状态、网络注册/RAT/PLMN/运营商、LTE/NR5G 信号指标，以及 IPv4/IPv6 双栈链路和收发包计数）。

## 安装位置与 PATH

随系统镜像 `NGPUADD2` addon 一并打包并完成 4K 页签名和 trust cache 注册：

- **实际二进制位置**：`/private/var/ngpu/bin/cellctl`（与 `cellulard` 同一信任包）
- **macOS 标准命令行入口**：`/usr/local/bin/cellctl`（指向 `/private/var/ngpu/bin/cellctl` 的符号链接，由 `cellulard` 启动时自动创建并校验）
- **PATH 注册**：`/etc/paths.d/unixnu-cellular`（内容为 `/usr/local/bin`，配合系统默认 `/etc/paths` 与 `/usr/libexec/path_helper`，新开终端即可直接执行 `cellctl`）

如果需要在当前终端立即刷新 `PATH`：

```sh
eval "$(/usr/libexec/path_helper -s)"
command -v cellctl
```

> 说明：由于 macOS 27 系统卷为只读/受保护快照，`/usr/local/bin` 与 `/etc/paths.d` 是第三方 CLI 工具的标准可写位置。若某次启动中 `/usr/local/bin` 或 `/etc/paths.d` 不可写，可通过串口日志中的 `cellulard: cli install ...` 查看具体 `errno`，并仍可直接运行 `/private/var/ngpu/bin/cellctl`。

## 子命令

### 1. 读取当前运行态（推荐）

```sh
cellctl status
cellctl status --json
cellctl status --status-file /var/run/cellulard.status
```

- 读取 `cellulard` 实时写入的 `/var/run/cellulard.status`（JSON）。
- 无需抢占 `CellularModemControl` 会话，`cellulard` 运行时可随时调用。
- 文本输出包含：
  - `Phase` / `Interface`（例如 `en1`）/ `Primary Rank`（`Last`，Wi-Fi 优先）
  - `Modem Ready` / `Revision` / `IMEI` / `IMEISV` / `MEID` / `Phone (MSISDN)`
  - `SIM`（卡数量与状态）/ `Network`（注册态、PS 附着、RAT、PLMN、运营商）
  - `LTE Signal` / `NR5G Signal`（仅在有有效值时显示）
  - `Link`（IPv4 地址、网关、MTU、动态存储发布状态）
  - `IPv6`（双栈状态 `ipv6_state`、地址/前缀长度、IPv6 网关）
  - `Counters`（`tx`、`rx`、`arp_replies`、`nd_replies`）
- 加上 `--json` 可原样输出 JSON，便于脚本处理（包含 `has_ipv6`、`ipv6_state`、`ipv6_addr`、`ipv6_prefix_len`、`ipv6_gw`、`ipv6_dns1`、`ipv6_dns2` 等字段）。

### 2. 直接通过 IOKit 查询基带

```sh
cellctl query
cellctl query --json --timeout-ms 2000
```

- 通过 macOS `IOKit` 直连 `CellularModemControl`，使用内置纯 Rust QMI 编解码器查询 `DMS 0x23/0x24/0x25`、`UIM 0x2f`、`NAS 0x24/0x4f`。
- **注意**：`CellularModemControl` 为独占会话。若 `cellulard` 正在运行，需先停止守护进程后再执行 `cellctl query`，查询完成后恢复：

```sh
sudo launchctl bootout system/org.unixnu.cellulard
cellctl query
sudo launchctl bootstrap system /Library/LaunchDaemons/org.unixnu.cellulard.plist
```

### 3. 解码原始 QMI 响应

```sh
cellctl decode-qmi <rev|msisdn|ids|uim|nas|signal> <hex>
```

示例（仅解码字节格式，不含真实设备信息）：

```sh
cellctl decode-qmi rev 02010023000a0002040000000000010300465731
```

在 macOS 和 Linux 宿主机上均可用。

## 构建与测试

### 宿主机测试与编译

```sh
cargo test
cargo build --release
```

### Linux 交叉编译 macOS `arm64` 版本

需预先安装 Rust 目标 `aarch64-apple-darwin` 并准备 `clang-24`、`MacOSX26.5.sdk`、`ld` 和 `codesign`：

```sh
rustup target add aarch64-apple-darwin

# rustc 会向 linker 传入原始 ld64 参数（-syslibroot macosx / -platform_version），
# 需通过包装脚本直接调用 cctools ld 并替换为本地 SDK 路径与目标版本：
cat > /tmp/rust-mac-ld.sh <<SH
#!/usr/bin/env bash
set -euo pipefail
args=()
while [[ \$# -gt 0 ]]; do
  case "\$1" in
    -syslibroot)
      args+=("-syslibroot" "$SDK")
      shift 2
      ;;
    -platform_version)
      args+=("-platform_version" "macos" "26.0.0" "26.5.0")
      shift 4
      ;;
    *)
      args+=("\$1")
      shift
      ;;
  esac
done
exec "$LD" "\${args[@]}"
SH
chmod +x /tmp/rust-mac-ld.sh

CARGO_TARGET_AARCH64_APPLE_DARWIN_LINKER=/tmp/rust-mac-ld.sh \
  cargo build --release --target aarch64-apple-darwin

# macOS 上可直接使用系统 codesign；Linux 上对 arm64 (subtype=0) 需使用支持 arm64 的
# 4 KiB 页 ad-hoc 签名工具（-a arm64）并校验：
codesign --force --sign - --pagesize 4096 \
  --identifier org.unixnu.cellctl \
  target/aarch64-apple-darwin/release/cellctl
codesign --verify --strict target/aarch64-apple-darwin/release/cellctl
```

之后将签名后的 `cellctl` 放入 addon 的 `bin/cellctl`，并将其 4K 页 CDHash 一并追加到 trust bundle 即可。
