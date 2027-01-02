# Mackie Control Universal (MCU) & SSL UF8 Technical Blueprint for `open-ptcon`

> Verified against the Emagic/Apple *Logic Control User's Manual* (MIDI Implementation Appendix), Apple Logic Pro Control Surfaces MCU behavior, REAPER CSI (Control Surface Integrator), DrivenByMoss, TouchMCU, and Solid State Logic UF8 / SSL 360° documentation.

---

## 1. Standard MCU MIDI Protocol Wire Reference

### 1.1 Motorized Faders (14-bit Pitch Bend) & Capacitive Touch
- **Fader Position (Bidirectional — Pitch Bend `0xEn`)**:
  - `0xE0..0xE7` = Strips 1–8 (MIDI Ch 1–8), `0xE8` = Master Fader (MIDI Ch 9).
  - Payload: `[0xE0 | ch, lsb (0..127), msb (0..127)]` → unsigned 14-bit `u14 = (msb << 7) | lsb` (`0..16383`).
  - Unity gain (`0.0 dB`): standard MCU places `0 dB` at ~`75%` (`u14 ≈ 12288`), matching Pro Tools EUCON's 10-bit `0..1023` (`0 dB = 767`, `74.98%`) with lossless round-trip mapping: `u14 = round(idx * 16383 / 1023)` and `idx = round(u14 * 1023 / 16383)`.
- **Capacitive Fader Touch (Surface → Host — Note On `0x90`, Ch 1)**:
  - Notes `0x68..0x6F` (104–111) = Strips 1–8; `0x70` (112) = Master Fader.
  - Velocity `0x7F` = Touched, `0x00` (or `0x80` Note Off) = Released.
  - Safety invariant: suppress host fader echo while touched; force-release all held touches on bank switch or adapter shutdown so Pro Tools automation never sticks.

### 1.2 V-Pot Relative Encoders & LED Rings (`0xB0`, Ch 1)
- **Encoder Rotation (Surface → Host)**: `CC 0x10..0x17` (16–23) for Strips 1–8.
  - Sign-magnitude: CW `0x01..0x0F` (`+1..+15`), CCW `0x41..0x4F` (`-1..-15`).
  - Decode: `steps = val & 0x3F; delta = (val & 0x40) ? -steps : steps`.
- **LED Ring Feedback (Host → Surface)**: `CC 0x30..0x37` (48–55).
  - Bit layout `0 c m1 m0 v3 v2 v1 v0`: bit 6 (`0x40`) = center dot; bits 5–4 = mode (`0x00` Single Dot, `0x10` Boost/Cut, `0x20` Wrap/Fill, `0x30` Spread); `v = 0x01..0x0B` (or `0x01..0x06` for Spread).

### 1.3 Standard Strip & Global Note Table (`0x90`, Ch 1)
- **TX (Surface → Host)**: `0x7F` press / `0x00` release.
- **RX (Host → Surface LEDs)**: `0x00` Off / `0x01` Flash / `0x7F` Solid On.

| Hex Range | Dec | Group | Standard MCU / Logic Control Mapping |
| :--- | :--- | :--- | :--- |
| `0x00..0x07` | 0–7 | **Strip Rec** | Record Arm Ch 1–8 |
| `0x08..0x0F` | 8–15 | **Strip Solo** | Solo Ch 1–8 |
| `0x10..0x17` | 16–23 | **Strip Mute** | Mute / Cut Ch 1–8 |
| `0x18..0x1F` | 24–31 | **Strip Select** | Select Ch 1–8 |
| `0x20..0x27` | 32–39 | **V-Pot Push** | V-Pot Encoder Switch Ch 1–8 |
| `0x28..0x2D` | 40–45 | **V-Pot Assign** | `0x28` Track, `0x29` Send, `0x2A` Pan/Surround, `0x2B` Plug-in, `0x2C` EQ, `0x2D` Instrument |
| `0x2E..0x31` | 46–49 | **Bank / Channel** | `0x2E` Bank Left (-8), `0x2F` Bank Right (+8), `0x30` Channel Left (-1), `0x31` Channel Right (+1) |
| `0x32..0x35` | 50–53 | **Display / Flip** | `0x32` Flip (Fader ↔ V-Pot), `0x33` Global View, `0x34` Name/Value, `0x35` SMPTE/Beats |
| `0x36..0x3D` | 54–61 | **Function Keys** | F1 (`0x36`) .. F8 (`0x3D`) — primary Soft Keys / User Macros |
| `0x46..0x49` | 70–73 | **Modifiers** | `0x46` Shift, `0x47` Option, `0x48` Control, `0x49` Alt/Command |
| `0x4A..0x4F` | 74–79 | **Automation** | `0x4A` Read/Off, `0x4B` Write, `0x4C` Trim, `0x4D` Touch, `0x4E` Latch, `0x4F` Group |
| `0x50..0x53` | 80–83 | **Utilities** | `0x50` Save, `0x51` Undo, `0x52` Cancel, `0x53` Enter |
| `0x54..0x5A` | 84–90 | **Transport Aux** | `0x54` Marker, `0x55` Nudge, `0x56` Cycle/Loop, `0x57` Drop, `0x58` Replace, `0x59` Click, `0x5A` Global Solo |
| `0x5B..0x5F` | 91–95 | **Transport** | `0x5B` Rewind, `0x5C` Fast Forward, `0x5D` Stop, `0x5E` Play, `0x5F` Record |
| `0x60..0x65` | 96–101 | **Nav / Scrub** | `0x60` Up, `0x61` Down, `0x62` Left, `0x63` Right, `0x64` Zoom, `0x65` Scrub |
| `0x68..0x70` | 104–112 | **Fader Touch** | Strips 1–8 (`0x68..0x6F`), Master (`0x70`) |

- **Jog / Scrub Wheel**: `CC 0x3C` (60) on Ch 1, same sign-magnitude delta format.

### 1.4 Metering, LCD Scribble Strips, Track Color & Handshake SysEx
- **Meters (Host → Surface)**: Channel Aftertouch `[0xD0, (ch << 4) | level]` (`ch = 0..7`, `level = 0..12`, `0x0E` clip, `0x0F` clear clip).
  - Enable per-channel meters via SysEx: `F0 00 00 66 <id> 20 <ch> 03 F7` (or `07` for LCD meter), global vertical/horizontal `F0 00 00 66 <id> 21 <0|1> F7`.
- **LCD Scribble Strips (`0x12`)**: `F0 00 00 66 <id> 12 <offset> <ascii...> F7` (2 rows × 56 printable ASCII chars = 7 chars/strip; row 0 offset `0x00`, row 1 offset `0x38`). Model ID `0x14` = MCU Main, `0x15` = MCU Extender.
- **Track Color SysEx (`0x72`)**: `F0 00 00 66 <id> 72 <c0..c7> F7` (`0=Off, 1=Red, 2=Green, 3=Yellow, 4=Blue, 5=Magenta, 6=Cyan, 7=White`). Supported on Behringer X-Touch / Ardour / CSI, **not** parsed by SSL UF8 in standard MCU mode.
- **Passive Challenge-Response Handshake (`0x01` → `0x02`)**: Reply within 300 ms to `F0 00 00 66 <id> 01 <s0..s6> <l1..l4> F7` with `02 <s0..s6> <r1..r4> F7` so genuine Mackie/Emagic hardware also connects seamlessly.

---

## 2. SSL UF8 Deep-Dive (Priority #1 Device)

### 2.1 Why UF8 (Logic/Reaper MCU) → `open-ptcon` → Pro Tools EUCON Beats HUI
SSL 360° exposes **3 switchable DAW Layers** (`LAYER 1–3`) over **12 Virtual MIDI ports** (`SSL V-MIDI Port 1..4` = Layer 1, `5..8` = Layer 2, `9..12` = Layer 3), supporting up to **4 cascaded UF8s = 32 channels**.

| Capability | UF8 → Pro Tools Legacy HUI | UF8 (MCU) → `open-ptcon` → Pro Tools EUCON (`EuDOF`) |
| :--- | :--- | :--- |
| **Fader Resolution** | Legacy dual-CC HUI with 1s ping timeout | Full 14-bit MCU ↔ 10-bit lossless EUCON (`0..1023`, `0 dB = 767`) |
| **Scribble Strips** | 4-char HUI cap (unless SSL 360° PTSL workaround) | Native 7-char × 2-row live Track Name + dB / Pan / Send / AAX values |
| **Banking & Cascading** | 8-track HUI chunks (max 32, bank-sync drift) | Native EUCON Bank Link PT + `open-ptcon` `LinkedBank` 1–4 UF8 cascading |
| **Sends & AAX Plug-ins** | Clumsy 4-char HUI paging | Direct EUCON Sends A–J + full AAX parameter names & values |
| **Soft Keys** | Brittle OS keyboard shortcuts | Direct invocation of all **1,211 native Pro Tools commands** via `GlobalCommand` |

### 2.2 Recommended SSL 360° Profile & Key Quirks
- **Recommended SSL 360° Layer Profile**: **Logic Pro** (#1 cleanest canonical MCU mapping & standard `0 dB ≈ 75%` curve) or **Reaper** (#2, virtually identical MCU wire protocol). Avoid Cubase profile unless matching its `+6/+12 dB` curve.
- **Port Topology & Cascading**:
  - Port 1 (`SSL V-MIDI Port 1`) = Master (`sysex_device_id = 0x14`, `group_order = 0`);
  - Ports 2–4 (`SSL V-MIDI Port 2..4`) = Extenders (`sysex_device_id = 0x15`, `group_order = 1..3`);
  - Plug directly into `open-ptcon`'s existing `SurfaceBridge` `LinkedBank` mode!
- **Feedback Loop Rule**: Never bind Pro Tools' built-in HUI/MIDI driver to the same `SSL V-MIDI Port` used by `open-ptcon`.
- **Track Color Reality Check**: SSL UF8 does **not** parse MCU `0x72` color SysEx (TFT color bars are proprietary to SSL 360° USB/PTSL). Set `"color_sysex_mode": "none"` in `profiles/ssl_uf8_mcu/`, while keeping `"mcu_72_8color"` enabled for Behringer X-Touch.
- **CHANNEL Encoder FOCUS Mode**: Handled at the OS level by SSL 360° as a high-res mouse-wheel emulator over any Pro Tools plugin knob under the cursor — works transparently alongside `open-ptcon`!

---

## 3. Mainstream Open-MCU Device Matrix

| Feature | **SSL UF8** *(Priority #1)* | **Behringer X-Touch** | **Icon QCon Pro G2 / P1-M** | **PreSonus FaderPort 8 / 16** |
| :--- | :--- | :--- | :--- | :--- |
| **Ports** | SSL 360° `SSL V-MIDI Port 1..12` (1–4 units) | USB MIDI / RTP-MIDI | USB MIDI (P1-M multi-port) | USB MIDI (boot DAW mode) |
| **Faders & Touch** | 8× 14-bit PB + Touch (no master) | 8+1 Master, 14-bit PB + Touch | 8+1 Master, 14-bit PB + Touch | 8 or 16 faders + Touch |
| **LCD SysEx** | Std `0x12` (2×56 ASCII) | Std `0x12` (2×56 ASCII) | Std `0x12` (**must send full 56-byte rows**) | Std `0x12` in MCU mode (proprietary `00 01 06` in Native mode) |
| **Color SysEx** | None over MCU | **`0x72` 8-color SysEx** | None / iMap-specific | Native mode only |
| **7-Seg Timecode** | None | Full 12-digit (`CC 0x40..0x4B`) | Full 12-digit | None |

~90% of wire behavior is shared standard MCU. The remaining ~10% reduces cleanly to declarative JSON profile options (`sysex_device_id`, `lcd_mode`, `color_sysex_mode`, `has_master_fader`, `has_timecode_7seg`, `soft_key_commands`).

---

## 4. Planned `open-ptcon` C++20 Implementation Architecture (Next Milestone)

1. **`src/platform/midi_port.hpp`**: Zero-dependency `IMidiBackend` abstraction (`CoreMIDI` on macOS with hot-plug `kMIDIMsgSetupChanged`, `WinMM` on Windows, `MockMidiBackend` for offline CTest).
2. **`src/adapters/mcu_codec.{hpp,cpp}`**: Pure stateless MCU encoder/decoder (14-bit Pitch Bend ↔ lossless 10-bit EUCON, V-Pot deltas & LED rings, `0xD0` meters, full 56-byte `0x12` LCD SysEx with UTF-8 → ASCII sanitizer, optional `0x72` color SysEx, passive `0x01→0x02` handshake).
3. **`src/adapters/midi_mcu_adapter.{hpp,cpp}`**: Auto-discovers `SSL V-MIDI Port 1..4` (and generic MCU ports), registers each port into `SurfaceBridge` with `LinkedBank` cascading, manages per-port V-Pot Assign (`Pan`/`Send`/`Plugin`) & `Flip` state + 2×56 LCD diff cache + safe touch release on bank/shutdown.
4. **Declarative MCU Profiles (`profiles/ssl_uf8_mcu/`, `profiles/xtouch_mcu/`, etc.)**: Extend `ProfileRegistry` with `"transport": "midi_mcu"` so adding any MCU controller or customizing UF8 F1–F8 Soft Keys → Pro Tools `GlobalCommand` requires **zero C++ recompilation**.
