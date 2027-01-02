# open-ptcon Headless Control Plane API (`/api/v1` + `/ws`)

`opendof-bridge` is strictly **frontend/backend decoupled**. The built-in `web-test/*.html` pages are purely reference clients that consume the same HTTP + WebSocket Control Plane API available to any external small desktop console (Tauri, Electron, SwiftUI, Qt, or standalone Vite/React app).

## 1. Running Pure Headless (No Built-In Web Pages)

```bash
./build/opendof-bridge --headless --osc-port 9000 --http-port 8080 --profiles-dir profiles --coexistence auto
```

- All HTTP endpoints return `Access-Control-Allow-Origin: *` and support `OPTIONS` CORS preflight (`204 No Content`).
- Reference HTML pages can also point at a remote/separate backend via `?api=http://127.0.0.1:8080`.

## 2. Versioned REST Endpoints (`/api/v1/*`)

| Method | Path | Purpose |
| :--- | :--- | :--- |
| `GET` | `/api/v1/info` | Service metadata, `api_version`, `headless` flag, and endpoint directory |
| `GET` | `/api/v1/diagnostics` | Live engine health (`host_state`, `conn_epoch`, `session_instance_id`, `topology_rev`, `unsafe_slots`, `eucontrol_running`, `coexistence_mode`, etc.) |
| `GET` | `/api/v1/coexistence` | M4 Avid S1 / EuControl coexistence status (`mode`, `protools_running`, `eucontrol_running`, `mc_client_running`, `bank_link_write_suppressed`, `our_node_id`, `our_mdns_service`) |
| `POST` | `/api/v1/coexistence` | Switch coexistence mode: `{"mode": "auto" \| "coexist_passive" \| "standalone"}` |
| `GET` | `/api/v1/devices` | List all connected OSC / Web / MIDI surfaces with live `bank_offset`, `bank_size`, `follow_mode`, `bank_group`, `group_order`, `profile_id` |
| `POST` | `/api/v1/device/config` | Hot-update a device without disconnecting: `{"device_id": "...", "profile_id": "...", "follow_mode": "independent" \| "linked" \| "mirror" \| "follow", "bank_group": "main", "group_order": 0, "bank_size": 8, "bank_link_pt": true}` |
| `GET` | `/api/v1/profiles` | List all installed Tier-1 declarative JSON profiles + routes |
| `POST` | `/api/v1/profiles/import` | Validate & install a single-file or `{"manifest","mapping"}` JSON profile bundle to `profiles/<id>/` |
| `POST` | `/api/v1/profiles/reload` | Rescan `profiles/` directory on disk |
| `POST` | `/api/v1/profiles/delete` | Uninstall a non-builtin profile (`{"id": "..."}` or `?id=...`) |
| `GET` | `/api/v1/tracks` | Live Pro Tools tracks in visual Mix/Edit order (`index`, `name`, `guid`, `channel_format`, `output_routing`, `has_panner_2d`, `fader_norm`, `mute`, `solo`, `selected`, `rec_arm`) |
| `GET` | `/api/v1/track/{idx}/pan` | Read all Mode-5 Surround/Atmos panner parameters with live `TSIL` + `0x002F` values |
| `GET` | `/api/v1/track/{idx}/plugins` | List mounted AAX plugins on slots A–J |
| `GET` | `/api/v1/track/{idx}/sends` | List active Sends A–J |
| `GET` | `/api/v1/commands[?q=...]` | Enumerate all 1,211 Pro Tools native commands |

## 3. Real-Time WebSocket Control Plane Events (`ws://127.0.0.1:8080/ws`)

Every WebSocket frame uses the uniform JSON envelope `{"addr": "/...", "args": [...]}`:

- **Control Plane Management Push Events** (zero polling required for desktop consoles):
  - `{"addr": "/bridge/devices_changed", "args": [<device_count>]}`
  - `{"addr": "/bridge/profiles_changed", "args": [<profile_count>]}`
  - `{"addr": "/bridge/coexistence_changed", "args": ["auto"|"coexist_passive"|"standalone", 0|1]}`
  - `{"addr": "/bridge/state", "args": ["READY"|"WAITING_PROTOOLS"|...]}`
- **Live Surface & Panner Streaming Events**:
  - Strip faders, meters, mute/solo/select/rec, names, colors (`/strip/{n}/...`)
  - Surround/Atmos Panner live `TSIL` parameter updates (`/panner/param`), track focus (`/panner/focus`), and topology hot-refresh (`/panner/tracks_updated`)
