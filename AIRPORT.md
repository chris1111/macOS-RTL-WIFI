# Native macOS 26 (Tahoe) AirPort Target (`macOS-RTL-WIFI-AirPort`)

This project ships two separate Xcode targets in `macOS-RTL-WIFI.xcodeproj`:

| Target | Output | Purpose | Default |
|---|---|---|---|
| `macOS-RTL-WIFI` | `macOS-RTL-WIFI.kext` | Existing `RtWlanU` / `RTLWiFiBar.app` driver (macOS 11–26) | Yes (`Create_Build.tool`, PKG, `Install_RealMac.command`) |
| `macOS-RTL-WIFI-AirPort` | `macOS-RTL-WIFI-AirPort.kext` | Experimental native macOS 26 (Tahoe) AirPort (`IO80211Controller` / WCL / Skywalk) driver | No (opt-in target) |

The native AirPort target uses macOS 26's built-in WCL/Skywalk `IO80211Controller` ABI directly: **no root patches, no `IO80211FamilyLegacy.kext`, no `IOSkywalkFamily` downgrade/block, and no `RTLWiFiBar.app`.**

## Requirements

- Intel Mac (`x86_64`) running **macOS 26.x (Tahoe, Darwin 25.x)**
- **Xcode 26** with command-line tools selected
- OpenCore or Clover (do **not** load `macOS-RTL-WIFI.kext` and `macOS-RTL-WIFI-AirPort.kext` at the same time — both use bundle identifier `com.rtlwifi.macos.driver` and match the same USB IDs)

## Build

```bash
xcodebuild -project macOS-RTL-WIFI.xcodeproj \
  -target macOS-RTL-WIFI-AirPort \
  -configuration Release \
  SYMROOT="$PWD/Build/sym" \
  OBJROOT="$PWD/Build/obj" \
  build
```

Output: `Build/sym/Release/macOS-RTL-WIFI-AirPort.kext`

The default packaging script (`./Create_Build.tool`), `PKG/`, and `tools/Install_RealMac.command` remain unchanged and continue to build and package only the default `macOS-RTL-WIFI` (`RtWlanU` / `RTLWiFiBar.app`) target.

## Install (OpenCore / Clover)

1. Remove or disable any existing `macOS-RTL-WIFI.kext` entry in your bootloader (`EFI/OC/Kexts/` or `EFI/CLOVER/kexts/Other/`).
2. Remove or disable `RTLWiFiBar.app` and `Wlan.Software.plist` if previously installed.
3. Do **not** add `IO80211FamilyLegacy.kext` or block/downgrade `IOSkywalkFamily`.
4. Copy `macOS-RTL-WIFI-AirPort.kext` to `EFI/OC/Kexts/` (and add it under `Kernel > Add` in `config.plist`) or `EFI/CLOVER/kexts/Other/`.
5. Restart, plug in the adapter, and connect using the native **macOS Wi-Fi menu** (Private Wi-Fi Address is supported; `ic_myaddr` stays synced with `en*`).

## Architecture

- **`Driver/AirPort/Info.plist`**: Matches USB dongles to `RTWUSBWrapper`, attaches `RTWUSBController` (`IONetworkRootType: airport`), and declares `corecapture`, `IO80211Family`, and `IOSkywalkFamily` dependencies. Generated directly from `Driver/Info.plist` with minimal formatting changes.
- **`Driver/AirPort/RTWUSBWrapper.{hpp,cpp}`**: Two-stage USB `IOService` wrapper owning `IO80211WorkQueue`.
- **`Driver/AirPort/RTWAirPortEthernetInterface.{hpp,cpp}`**: BSD `IOEthernetInterface` shim (subtype `3`, `prepareBSDInterface`, Skywalk provider forwarding once attached, packet normalization).
- **`Driver/AirPort/RTWAirPortSkywalkInterface.{hpp,cpp}` & `RTWWCL.hpp`**: `IO80211InfraProtocol` WCL adapter (scan, join, Open/WEP/WPA1/WPA2-PSK/802.1X PMKSA, transition-mode RSN handling, BSS/beacon/rate/MCS/channel/RSSI/traffic queries, LQM updates) plus stubs for remaining pure virtuals.
- **`Driver/AirPort/RTWAirPortControllerMethods.inc`**: `IO80211Controller` methods, CoreCapture log/fault pipes, power/country/MAC handling (`ic_myaddr` synced alongside `ac_enaddr`), and push-model compatibility (`IOGatedOutputQueue` + `outputPacket`).
- **`Headers/Airport/` & `Headers/Airport/macOS26/`**: macOS 26 AirPort/WCL headers with `RTWAirport26.h` umbrella header.
- **Excluded legacy files**: `RtWlanUClass.cpp`, `RTWUserClient.cpp`, and `RtWlanUCompat.cpp` are omitted from the `macOS-RTL-WIFI-AirPort` target (and also guarded with `#ifndef AIRPORT_WCL`).

## Hardware Testing Status

- **Verified working:** **RTL8188EU (`0bda:8179`)** on **macOS 26.7.5** (Darwin 25.6.0, `x86_64`) via OpenCore — network listing, Private Wi-Fi Address sync, WPA2-PSK 4-way handshake (`RTWDiagWPAPortValid=1`), and active DHCP link (`IOLinkStatus=3`).
- **Not yet tested in WCL mode:** all other chip families (RTL8192EU, RTL8821AU, RTL8822BU, RTL8821CU, RTL8723BU, etc.) compile into the same kext but require field testing before replacing the default `RtWlanU` driver.

## Known Limitations

- Targets macOS 26.x (Darwin 25.x) only; older macOS versions should use the default `macOS-RTL-WIFI` target.
- WPA3-only, mandatory PMF, AWDL/AirDrop, and MLO are not supported.
- Because `rtwn` has no off-channel background scan engine, scan requests while associated (`IEEE80211_S_RUN`) return cached BSS entries so the live link is not dropped.

## Diagnostics

Under `AIRPORT_WCL=1`, `watchdogAction()` periodically publishes `RTWDiag*` counters (including `RTWDiagWPA*`, `RTWDiagTXEapol*`, `RTWDiagWPAPortValid`, `RTWDiagWPADeauthReason`, and `RTWDiagRXDataToUs`) on the `RTWUSBController` IORegistry node:

```bash
ioreg -l -r -c RTWUSBController -w0 | grep -v IOReportLegend | grep -E "RTWDiag|IOLink|IOMAC"
```

## License & Attribution

GPL-2.0 — see [LICENSE-GPL-2.0.txt](LICENSE-GPL-2.0.txt).

The macOS 26 AirPort/WCL headers (`Headers/Airport/`) and WCL adapter structure (`Driver/AirPort/`) are adapted from [`laobamac/itlwm`](https://github.com/laobamac/itlwm) (GPL-2.0).
