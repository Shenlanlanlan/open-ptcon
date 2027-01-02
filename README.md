# open-ptcon

> **Zero-dependency C++20 native Pro Tools EUCON (`EuDOF` + `EUBM`) core engine & control-surface bridge daemon** (`opendof-bridge`) — connect mobile OSC apps, Web virtual mixers, DIY hardware controllers, and third-party surfaces directly to Pro Tools **without running `EuControl.app` or `MC_Client`**.
>
> **零外部重依赖的 C++20 原生 Pro Tools EUCON（`EuDOF` + `EUBM`）核心协议引擎与控台桥接守护进程** —— 无需启动 `EuControl.app` 或 `MC_Client`，直接把手机 OSC、网页虚拟控台、DIY 硬件和第三方控台连上 Pro Tools。

---

## Architecture / 架构概览

```
[Phone OSC / TouchOSC]   [Web Virtual Mixer]   [Future DIY / USB / Third-Party Surface]
         \                       |                       /
          v                      v                      v
  ┌──────────────────────────────────────────────────────────┐
  │  Adapters: osc_udp_adapter (UDP) + web_ws_adapter (WS)   │
  └───────────────────────────┬──────────────────────────────┘
                              v
  ┌──────────────────────────────────────────────────────────┐
  │  SurfaceBridge: Multi-device Bank Views, Bank Link PT,   │
  │  Shared Upstream Subscriptions, Touch Anti-Echo,         │
  │  Non-blocking Drop-Old-Keep-Latest Egress (30 FPS Meter) │
  └───────────────────────────┬──────────────────────────────┘
                              v
  ┌──────────────────────────────────────────────────────────┐
  │  EuDOFEngine (C++20 Core):                               │
  │   • Streaming DofFramer + OrderedSendQueue + Token Guard │
  │   • TopologyAndSubscriptionManager + SlotAllocator       │
  │   • MeterEngine (Fixed UDP EUBM + 0x008D + Anti-Flash)   │
  │   • Sync Callback ACK Bypass (0x0012/0x0004/0x0015/0x45) │
  └───────────────────────────┬──────────────────────────────┘
                              v
         [Local Loopback TCP (EuDOF) + UDP (EUBM) <-> Pro Tools]
```

### Design Principles / 设计原则
- **Pure C++20, Zero External Heavy Dependencies**: Builds out-of-the-box with CMake + Clang/GCC (`-std=c++20 -Wall -Wextra -Wpedantic`, 0 warnings).
- **Control-Surface Bridge Only**: Dedicated strictly to real-time hardware/software control-surface bridging (no bundled AI/Agent or macro-scripting layer).
- **Clean-Room Interoperability**: **NEVER bundles, links, or `dlopen`s Avid's `libEuCon2.dylib`**. Pro Tools itself loads its own EUCON runtime; `opendof-bridge` only checks disk presence to guide onboarding and communicates over local loopback EuDOF/EUBM sockets.
- **OS Isolation Layer (`src/platform/`)**: macOS implemented first (`dns-sd`, `scutil`, `lsof`); Windows stub (`src/platform/win_stub/`) preserves clean cross-platform boundaries.

---

## Verified Capabilities / 已实测通过的核心功能

Tested live against **Pro Tools 2026.4** on macOS (isolated temporary sessions, `EuControl.app` & `MC_Client` stopped):

| Area / 模块 | Capabilities / 功能 | Live Verification / 实测指标 |
|---|---|---|
| **Channel Strips / 通道条** | Track enumeration (names, colors, types), bidirectional Volume Faders (`et=1` Touch + 1024-step dB table), Mute / Solo / Select / Record Arm + LED callbacks | **1.53 ms** explicit-touch RTT / **2.30 ms** auto-touch RTT; Mute/Solo/Select **1.75–2.56 ms** |
| **Live Metering / 实时电平表** | `EUBM` UDP batched Main (`p23=63`) + Gain Reduction (`p23=73`) meters across multi-page banking, 30 FPS per-device throttling, zero slot leaks | 16-track Page 1 ↔ Page 2 verified (`-18.0 dBFS` → `0.7` exact, zero cross-talk, `unsafe_slots=0`) |
| **Open MCU MIDI Surfaces (SSL UF8 Priority #1) / 开放 MCU 控台接入** | Zero-dependency macOS `CoreMIDI` (`IMidiBackend`) + stateless `mcu_codec` + `MidiMcuAdapter`, lossless 14-bit Pitch Bend ↔ 10-bit EUCON faders, capacitive touch safety, 2×56 LCD SysEx, V-Pot Pan/Send/Plugin & Flip, `0xD0` meters, F1–F8 → 1,211 Pro Tools commands, 1–4 UF8 auto-cascading (`ssl_uf8_mcu` / `xtouch_mcu` / `generic_mcu`) | 7/7 CTest suites (`test_mcu_adapter`) + live macOS `CoreMIDI.framework` virtual UF8 smoke test (`tests/live/virtual_uf8_tester.py`) |
| **Multi-Surface, Cooperation & Profiles / 多设备协同与插件式 Profile** | Simultaneous UDP OSC + WebSocket devices, **4 cooperation modes** (`Independent`, `LinkedBank` gang/spill, `Mirror`, `FollowSelected`), **Bank Link PT**, **Tier-1 declarative JSON Profile system** (`profiles/<id>/`, hot plugin-style import via `/devices`, shipped `default_osc` / `touchosc_simple` / `diy_atmos_joystick`) | 6/6 CTest suites + live multi-device browser verification (linked `#1–8` + `#9–16` & live DIY profile install) |
| **M4 Official Avid S1 / EuControl Coexistence / 官方 S1 共存护航** | Collision-proof mDNS node ID (`2,000,000+`), live `EuControl`/`MC_Client` detection, switchable `auto` / `coexist_passive` / `standalone` modes that yield `0x71` Bank-Link writes to Avid S1 while keeping `0x7F` focus follow & independent faders/meters/panner active | Unit tested + zero-mutation live verifier (`tests/live/verify_m4_eucontrol_coexistence.py`) |
| **Headless Control Plane API / 前后端分离架构** | `--headless` pure-daemon mode, full CORS + `OPTIONS` preflight, versioned `/api/v1/*` REST API, and real-time WebSocket management events (`/bridge/devices_changed`, `/bridge/profiles_changed`, `/bridge/coexistence_changed`) for Tauri/Electron/SwiftUI/Qt consoles | Verified headless CORS/REST/WS contract (`docs/CONTROL_PLANE_API.md`) |
| **Transport & Global Commands / 走带与全局命令** | Play / Stop / Record / Loop + full **1,211 Pro Tools native commands** tree enumeration & execution | All **1,211** commands enumerated in **26.0 ms**; Play/Stop verified via PTSL |
| **Automation Mode / 自动化模式** | Read & set track Automation Mode (`Off`, `Read`, `Write`, `Touch`, `Latch`, `Touch/Latch`) via `role=19` + 12-entry table | `Off → Touch → Read` confirmed by live `0x002F` readback |
| **AAX Plugins / AAX 插件全控** | Headless plugin catalog browsing (45 categories), mount/unmount on slots A–J, read all parameters & live `TSIL` display strings, relative parameter nudge, bypass toggle (`prim=9` active LED), plugin window open/close (`Attr 80`) | Mounted `Dyn3 Compressor/Limiter`, nudged `Threshold` `-24.0 dB → -24.2 dB`, Bypass ON/OFF verified (`43–74 ms`), clean unmount |
| **Sends (A–J) & I/O Routing / 发送与路由** | Enumerate physical I/O & bus choices, assign Sends/Inputs/Outputs (no blind retry on timeout), list active sends, adjust send levels with `TSIL` readback | 7 physical + 53 buses enumerated; Send A assigned to bus in **695.8 ms** (zero timeout), level nudge verified |
| **Pan & 3D Surround / 声像与三维全景** | Mono/Stereo Pan (`mode=5` with mandatory Touch), 1:1 Pro Tools dual L/R Surround & Dolby Atmos 3D Panner (`/panner`), Link/Inverse switches, Height Mode, Zone Mask, Size/Divergence lock guard, live `TSIL` streaming + `0x002F` cold-readback | Live verified on Pro Tools 2026.4 Mono 7.1.2 Bed & Stereo Atmos Objects (bidirectional XY puck + all 13/30 parameters) |

---

## Quick Start / 快速上手 (macOS)

### 1. Build & Run Offline Unit Tests / 编译与离线单测
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

### 2. Run in Dry-Run Demo Mode (No Pro Tools Required) / 无 Pro Tools 离线体验
```bash
./build/opendof-bridge --dry-run --osc-port 9000 --http-port 8080 --web-dir web-test
```
Open `http://127.0.0.1:8080` in your browser to test the built-in virtual OSC mixer (16 simulated tracks).

### 3. Run Live with Pro Tools / 连接真实 Pro Tools
Prerequisites:
- Pro Tools installed with Avid EUCON enabled in **Setup → Peripherals → Ethernet Controllers → Enable EUCON** (requires Avid's EUCON workstation runtime installed on the system so Pro Tools loads its own `libEuCon2.dylib`).
- Quit `EuControl.app` (and `MC_Client` if running) so `opendof-bridge` connects cleanly without contention.

```bash
./build/opendof-bridge --osc-port 9000 --http-port 8080 --web-dir web-test
```
- **Browser Virtual Mixer**: `http://127.0.0.1:8080`
- **Pro Tools 1:1 Surround / Atmos 3D Panner**: `http://127.0.0.1:8080/panner`
- **Multi-Device Cooperation & Profile Manager**: `http://127.0.0.1:8080/devices`
- **Phone OSC Apps** (e.g. TouchOSC / Open Stage Control on the same Wi-Fi): point UDP OSC host to the LAN IP printed on startup, port `9000`, and send `/sync 1` to receive an immediate bank snapshot. You can bind any connected device to `touchosc_simple`, `diy_atmos_joystick`, or import a custom JSON Profile live at `/devices`.

---

## Default OSC Address Map / 默认 OSC 地址表

| OSC Address | Arguments | Direction | Description |
|---|---|---|---|
| `/sync` | `1` | Device → Bridge | Request full bank & host-state snapshot |
| `/bank/prev`, `/bank/next`, `/bank/offset` | `1` / `int` | Bidirectional | Page bank left/right or jump to 0-based track offset |
| `/bank/link_pt` | `0` or `1` | Bidirectional | Toggle bidirectional Bank Link PT |
| `/strip/{1..N}/fader` | `float [0..1]` | Bidirectional | Track volume fader |
| `/strip/{1..N}/touch` | `0` or `1` | Device → Bridge | Capacitive fader touch begin/end (optional; auto-touch supported) |
| `/strip/{1..N}/fader/text`, `/strip/{1..N}/name`, `/strip/{1..N}/color` | `string` | Bridge → Device | Live dB display, track name, `#rrggbb` color |
| `/strip/{1..N}/pan` | `float [-1..1]` | Bidirectional | Track primary Pan |
| `/strip/{1..N}/mute`, `solo`, `select`, `rec` | `0` or `1` | Bidirectional | Strip switches & live LED feedback |
| `/strip/{1..N}/meter`, `meter_gr` | `float [0..1]` (`-1` unavailable) | Bridge → Device | Live Main & Gain Reduction meters |
| `/strip/{1..N}/auto_mode` | `string` (`Read`/`Touch`/`Latch`/`Write`/`Off`) or `int 0..5` | Device → Bridge | Set track Automation Mode |
| `/strip/{1..N}/plugin/{a..j}/bypass` | `1` | Device → Bridge | Toggle insert slot bypass |
| `/strip/{1..N}/plugin/{a..j}/window` | `0` or `1` | Device → Bridge | Request plugin window open/close |
| `/strip/{1..N}/plugin/{a..j}/param` | `string name_or_idx, int delta` | Device → Bridge | Relative nudge on plugin parameter |
| `/strip/{1..N}/send/{a..j}/level` | `int delta` | Device → Bridge | Relative nudge on send level |
| `/selected/pan3d/xyz` | `float x, float y, float z` | Device → Bridge | 3D Surround / Atmos multi-axis pan gesture |
| `/selected/plugin/{a..j}/bypass\|window\|param` | same as above | Device → Bridge | Control plugin on currently selected track |
| `/transport/play`, `stop`, `record`, `loop` | `1` | Device → Bridge | Transport controls |
| `/cmd/exec` | `string path` | Device → Bridge | Execute any of Pro Tools' 1,211 native commands (e.g. `Edit/Undo`) |

### Local HTTP Control Plane API (`/api/v1/*`)
See [`docs/CONTROL_PLANE_API.md`](docs/CONTROL_PLANE_API.md) for the full headless REST + WebSocket contract (CORS enabled, `--headless` supported). Key endpoints on `--http-port` (default `8080`):
- `GET /api/v1/info` — service metadata & endpoint directory
- `GET /api/v1/coexistence` / `POST /api/v1/coexistence` — inspect & switch Avid S1 / EuControl coexistence mode (`auto` / `coexist_passive` / `standalone`)
- `GET /api/v1/profiles` / `POST /api/v1/profiles/import` / `POST /api/v1/profiles/reload` / `POST /api/v1/profiles/delete` — manage & hot-import Tier-1 declarative JSON device profiles
- `GET /api/v1/devices` / `POST /api/v1/device/config` — inspect connected surfaces and live-switch cooperation mode (`independent` / `linked` / `mirror` / `follow`), group/order, bank width, and bound profile
- `GET /api/v1/diagnostics` — live engine health, epoch/session/topology IDs, slot pool & queue counters
- `GET /api/tracks` — live track list
- `GET /api/commands[?q=filter]` — enumerate all 1,211 Pro Tools commands
- `GET /api/exec?q=<command_path>` — execute a global command
- `GET /api/track/{idx}/auto_mode[?set=Touch]` — read/set automation mode
- `GET /api/track/{idx}/pan` — read Pan parameters with live `TSIL` state
- `GET /api/track/{idx}/plugins` — list mounted AAX plugins
- `GET /api/track/{idx}/plugin/{a..j}/catalog[?cat=Dynamics]` — browse installed AAX catalog
- `GET /api/track/{idx}/plugin/{a..j}/mount?name=<plugin|none>[&cat=...]` — mount/unmount AAX plugin
- `GET /api/track/{idx}/plugin/{a..j}/params` / `param?name=...&delta=...` / `bypass` / `window?open=1`
- `GET /api/track/{idx}/sends` / `io_options?target=send&slot=0` / `route?target=send&cat=bus&delta=1&slot=0` / `send/{a..j}/level?delta=...`

---

## Project Status & Roadmap / 当前状态与路线图

- **Completed**: C++20 core engine, full EUCON protocol feature parity (faders, switches, meters, multi-page banking, Nudge, Bank Link PT, transport, automation mode, AAX plugins, sends/I/O, 1,211 commands, 1:1 Pro Tools Surround/Atmos 3D Panner), **Open MCU MIDI Adapter (CoreMIDI + SSL UF8 / X-Touch / Generic MCU + 1–4 UF8 auto-cascading + virtual UF8 tester)**, **Multi-Device Cooperation Modes (`Independent` / `LinkedBank` / `LinkS1` / `Mirror` / `FollowSelected`)**, **Tier-1 Declarative Device Profile System**, **M4 Avid S1 / EuControl Coexistence**, **Headless Control Plane API (`/api/v1/*`, CORS, WS events)**, and 7 offline CTest suites.
- **Upcoming**:
  - **Code Hygiene & Modularization** ([`docs/TECH_DEBT_AUDIT.md`](docs/TECH_DEBT_AUDIT.md)): Fix P0 thread-safety/edge-case items and split monolithic `engine.cpp` / `wire.cpp` / `web_ws_adapter.cpp`.
  - **M2.5 Endurance & Studio Hardening**: 30+ minute soak test, same-GUID clone switch, and disconnect/reconnect stress gate (runs against isolated temporary Pro Tools sessions).
  - **M5 Standalone Desktop Console (Folder/Group Tree Model) & Windows Port**: Lightweight native/desktop console consuming `/api/v1` + `/ws`, plus Windows `IPlatform` (`Bonjour` / Winsock2 / WinMM) port.

---

## Disclaimer / 免责声明

This is an independent open-source interoperability project built for personal hardware/software control-surface integration. It is **not** affiliated with, endorsed by, or sponsored by Avid Technology, Inc. Pro Tools and EUCON are trademarks of Avid Technology, Inc. No proprietary Avid binaries or libraries are included in this repository.

## License

[MIT](LICENSE)
