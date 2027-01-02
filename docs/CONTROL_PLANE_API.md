# open-ptcon Headless Control Plane API (`/api/v1` + `/ws`)

`opendof-bridge` is strictly **frontend/backend decoupled** and built **headless-first** in zero-dependency C++20.

> **Target Desktop UX Architecture**: The built-in `web-test/*.html` pages are strictly temporary developer test harnesses. The production desktop UX is a **lightweight native macOS Menu Bar app (SwiftUI / AppKit)** and **native Windows System Tray app** (no Electron / Node.js / bloated browser runtime), talking to the local `opendof-bridge --headless` daemon over `/api/v1/*` and `/ws?role=control`.

## 1. Running Pure Headless (Native Menu-Bar / Tray Backend Mode)

```bash
./build/opendof-bridge --headless --osc-port 9000 --http-port 8080 --profiles-dir profiles --coexistence auto
```

- All HTTP endpoints return `Access-Control-Allow-Origin: *` and support `OPTIONS` CORS preflight (`204 No Content`).
- Management clients (such as a native Menu Bar app) connect to `ws://127.0.0.1:8080/ws?role=control` so they receive live status & topology push events **without** registering as a virtual mixer surface.
- Reference HTML pages can also point at a separate backend via `?api=http://127.0.0.1:8080`.

## 2. Versioned REST Endpoints (`/api/v1/*`)

| Method | Path | Purpose |
| :--- | :--- | :--- |
| `GET` | `/api/v1/info` | Service metadata, `api_version`, `headless` flag, `native_client_ready`, and endpoint directory |
| `GET` | `/api/v1/diagnostics` | Live engine health (`host_state`, `conn_epoch`, `session_instance_id`, `topology_rev`, `unsafe_slots`, `eucontrol_running`, `coexistence_mode`, plus P1-3 `metrics` with `action_to_host_confirm_ms` & `host_auto_to_device_rx_ms` p50/p95/max) |
| `GET/POST` | `/api/v1/attention` | Read, set (`{"track_index": N}`), or clear (`{"clear": true}`) Pro Tools Attention track (`0x4D`) |
| `GET` | `/api/v1/coexistence` | M4 Avid S1 / EuControl coexistence status (`mode`, `protools_running`, `eucontrol_running`, `mc_client_running`, `bank_link_write_suppressed`, `our_node_id`, `our_mdns_service`, `daw_leftmost_track_*`, `daw_focus_track_*`) |
| `POST` | `/api/v1/coexistence` | Switch coexistence mode: `{"mode": "auto" \| "coexist_passive" \| "coexist_link_s1" \| "standalone"}` |
| `GET` | `/api/v1/midi/ports` | List all OS MIDI ports (CoreMIDI / WinMM) with attached status, `device_id`, `profile_id`, `group_order`, `is_extender`, `is_virtual` |
| `POST` | `/api/v1/midi/attach` | Attach an OS MIDI port or create a virtual MCU endpoint: `{"port_name": "...", "profile_id": "ssl_uf8_mcu", "group_order": 0, "is_extender": false, "create_virtual": false}` |
| `POST` | `/api/v1/midi/detach` | Safely release touches, clear LEDs, and detach a MIDI port: `{"port_name": "..."}` |
| `POST` | `/api/v1/midi/resync` | Re-send meter-enable SysEx, assign LEDs, and a fresh full LCD/fader/LED snapshot to an attached MIDI unit: `{"port_name": "..."}` |
| `POST` | `/api/v1/midi/rescan` | Reconcile OS MIDI hot-plug changes (detach vanished hardware, auto-attach newly plugged SSL UF8 / X-Touch / MCU ports) |
| `GET` | `/api/v1/devices` | List all connected OSC / Web / MIDI surfaces with live `bank_offset`, `bank_size`, `follow_mode`, `bank_group`, `group_order`, `s1_track_offset`, `profile_id` |
| `POST` | `/api/v1/device/config` | Hot-update a device without disconnecting: `{"device_id": "...", "profile_id": "...", "follow_mode": "independent" \| "linked" \| "mirror" \| "follow" \| "link_s1", "bank_group": "main", "group_order": 0, "s1_track_offset": 8, "bank_size": 8, "bank_link_pt": true}` |
| `GET` | `/api/v1/profiles` | List all installed Tier-1 declarative JSON profiles (`osc` and `midi_mcu`) |
| `POST` | `/api/v1/profiles/import` | Validate & install a single-file or `{"manifest","mapping"}` JSON profile bundle to `profiles/<id>/` |
| `POST` | `/api/v1/profiles/reload` | Rescan `profiles/` directory on disk |
| `POST` | `/api/v1/profiles/delete` | Uninstall a non-builtin profile (`{"id": "..."}` or `?id=...`) |
| `GET` | `/api/v1/tracks` | Live Pro Tools tracks in visual Mix/Edit order (`index`, `name`, `guid`, `channel_format`, `output_routing`, `has_panner_2d`, `fader_norm`, `mute`, `solo`, `selected`, `rec_arm`, `input_monitor`) |
| `GET` | `/api/v1/track/{idx}/pan` | Read all Mode-5 Surround/Atmos panner parameters with live `TSIL` + `0x002F` values |
| `GET` | `/api/v1/track/{idx}/plugins` | List mounted AAX plugins on slots A–J |
| `GET` | `/api/v1/track/{idx}/sends` | List active Sends A–J |
| `GET` | `/api/v1/commands[?q=...]` | Enumerate all Pro Tools native commands |

## 3. Real-Time WebSocket Control Plane Events (`ws://127.0.0.1:8080/ws?role=control`)

Every WebSocket frame uses the uniform JSON envelope `{"addr": "/...", "args": [...]}`:

- **Control Plane Management Push Events** (zero polling required for native Menu Bar / System Tray apps):
  - `{"addr": "/bridge/devices_changed", "args": [<device_count>]}`
  - `{"addr": "/bridge/midi_changed", "args": [<attached_midi_count>]}`
  - `{"addr": "/bridge/profiles_changed", "args": [<profile_count>]}`
  - `{"addr": "/bridge/coexistence_changed", "args": ["auto"|"coexist_passive"|"coexist_link_s1"|"standalone", 0|1]}`
  - `{"addr": "/bridge/state", "args": ["READY"|"WAITING_PROTOOLS"|...]}`
- **Live Surface & Panner Streaming Events**:
  - Strip faders, meters, mute/solo/select/rec, names, colors (`/strip/{n}/...`)
  - Surround/Atmos Panner live `TSIL` parameter updates (`/panner/param`), track focus (`/panner/focus`), and topology hot-refresh (`/panner/tracks_updated`)
