# cellulard

Generic macOS userspace QMI daemon that exposes a raw-IP cellular baseband through `CellularModemControl` and `CellularEthernet` as a secondary Ethernet interface (`PrimaryRank = Last`, keeping Wi-Fi strictly preferred).

## Features
- Drives `UIM → DMS → NAS → DPM/WDA → WDS` over the multiplexed QRTR `IOUserClient`.
- Dual-stack IPv4 + IPv6 dial-up using independent WDS client handles on the same mux (`kPortWds = 0x4004`, `kPortWds6 = 0x4005`); IPv6 falls back gracefully to `unavailable` without interrupting IPv4.
- Keeps the Ethernet link unplugged whenever no SIM card is present, radio is off, or `enabled=0`.
- Publishes `SCDynamicStore` keys with `PrimaryRank = Last` so macOS prefers Wi-Fi whenever connected.
- Atomically writes `/var/run/cellulard.status` (`0644`, strict UTF-8 JSON with GSM-7 PLMN unpacking fallback) and links `/private/var/ngpu/bin/cellctl` to `/usr/local/bin/cellctl` + `/etc/paths.d/unixnu-cellular` when bundled.

## Usage
```sh
cellulard --status
cellulard --apn internet --config /etc/cellulard.conf
```
