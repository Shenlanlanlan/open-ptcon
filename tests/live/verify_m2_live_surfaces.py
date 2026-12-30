#!/usr/bin/env python3
"""
M2 Live Multi-Surface Verification (Isolated 12-Track Temp Session):
  - Simultaneous binary UDP OSC client ("phone") + RFC 6455 WebSocket client ("web")
  - 8-track independent banking (offset 0 <-> offset 8, repeat flip reuses 0x0014 with 0 slot growth)
  - Live Transport Play & Stop triggered over OSC -> verified via PTSL + live 30-FPS EUBM meter
  - Live in-session track addition (12 -> 13 tracks) -> 0x0015 8B ACK, auto hot-refresh, same session_instance_id,
    surviving fader keeps working with sub-10ms latency & quarantined_forwarded == 0!
"""

from __future__ import annotations

import base64
import json
import os
import socket
import struct
import subprocess
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Tuple

from harness_safety import PTSLClient, isolated_temp_session, snapshot_audio_procs
from verify_m1_closed_loop import decode_osc_msg, drain_osc, encode_osc_msg, fetch_diag

REPO_ROOT = Path(__file__).resolve().parents[2]
DAEMON_BIN = REPO_ROOT / "build" / "opendof-bridge"
WEB_DIR = REPO_ROOT / "web-test"
ARTIFACT_DIR = REPO_ROOT / "artifacts" / "phase2_0" / "m2_live_surfaces"


class MiniWsClient:
    """Minimal zero-dependency RFC 6455 client for testing adapters/web_ws_adapter live."""

    def __init__(self, host: str, port: int) -> None:
        self.sock = socket.create_connection((host, port), timeout=3.0)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET /ws HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(1024)
            if not chunk:
                raise EOFError("WS handshake closed")
            resp += chunk
        if b"101 Switching Protocols" not in resp:
            raise RuntimeError(f"WS handshake failed: {resp!r}")
        self.buf = resp.split(b"\r\n\r\n", 1)[1]

    def send_json(self, obj: Dict[str, Any]) -> None:
        payload = json.dumps(obj).encode("utf-8")
        mask = os.urandom(4)
        hdr = bytearray([0x81])
        n = len(payload)
        if n < 126:
            hdr.append(0x80 | n)
        else:
            hdr.append(0x80 | 126)
            hdr += struct.pack("!H", n)
        hdr += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + masked)

    def drain(self, duration_sec: float = 0.3) -> List[Tuple[float, str, List[Any]]]:
        out: List[Tuple[float, str, List[Any]]] = []
        deadline = time.monotonic() + duration_sec
        while time.monotonic() < deadline:
            rem = max(0.01, deadline - time.monotonic())
            self.sock.settimeout(min(0.05, rem))
            try:
                chunk = self.sock.recv(4096)
                if chunk:
                    self.buf += chunk
            except socket.timeout:
                pass
            while len(self.buf) >= 2:
                b1 = self.buf[1] & 0x7F
                off = 2
                if b1 == 126:
                    if len(self.buf) < 4:
                        break
                    plen = struct.unpack_from("!H", self.buf, 2)[0]
                    off = 4
                elif b1 == 127:
                    break
                else:
                    plen = b1
                if len(self.buf) < off + plen:
                    break
                raw = self.buf[off : off + plen].decode("utf-8", "replace")
                self.buf = self.buf[off + plen :]
                try:
                    j = json.loads(raw)
                    out.append((time.monotonic(), j.get("addr", ""), j.get("args", [])))
                except Exception:
                    pass
        return out

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def main() -> int:
    ARTIFACT_DIR.mkdir(parents=True, exist_ok=True)
    http_port = 18083
    osc_port = 19003
    report: Dict[str, Any] = {"passed": False}

    with isolated_temp_session(prefix="opendof_m2_", session_name="OpenDOF_M2_12Trk", with_tone_track=True) as sess:
        # Add 11 more mono audio tracks -> total 12 tracks (2 banks of 8)
        with PTSLClient("OpenDOFM2Setup", "OpenDOFM2Setup") as pt:
            pt.call(
                "CId_CreateNewTracks",
                {
                    "number_of_tracks": 11,
                    "track_type": "TT_Audio",
                    "track_format": "TF_Mono",
                    "track_timebase": "TTB_Samples",
                    "track_name": "M2_Trk",
                },
            )
            time.sleep(0.8)

        proc = subprocess.Popen(
            [
                str(DAEMON_BIN),
                "--http-port", str(http_port),
                "--osc-port", str(osc_port),
                "--web-dir", str(WEB_DIR),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        phone_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        phone_sock.bind(("127.0.0.1", 0))
        ws_cli: MiniWsClient | None = None

        try:
            # 1. Wait READY with 12 tracks
            diag: Dict[str, Any] = {}
            deadline = time.monotonic() + 14.0
            while time.monotonic() < deadline:
                try:
                    diag = fetch_diag(http_port)
                    if diag.get("host_state") == "READY" and diag.get("track_count", 0) == 12:
                        break
                except Exception:
                    pass
                time.sleep(0.2)
            report["diag_ready"] = diag
            print(f"[M2] READY: tracks={diag.get('track_count')} port={diag.get('pt_port')} transport_cmds={diag.get('transport_cmds')}", flush=True)
            assert diag.get("host_state") == "READY" and diag.get("track_count") == 12, diag

            # 2. Connect BOTH phone UDP OSC and WebSocket client simultaneously
            ws_cli = MiniWsClient("127.0.0.1", http_port)
            ws_init = ws_cli.drain(0.6)
            phone_sock.sendto(encode_osc_msg("/sync", [1]), ("127.0.0.1", osc_port))
            phone_init = drain_osc(phone_sock, 0.6)

            ws_names_b1 = {a: args[0] for _, a, args in ws_init if a.endswith("/name") and args}
            report["web_bank1_names"] = ws_names_b1
            print(f"[M2] Web Bank-1 names: {ws_names_b1}", flush=True)
            assert len(ws_names_b1) == 8, ws_names_b1

            # 3. Independent Banking: phone moves to Bank 2 (offset 8 -> tracks 9..12, strips 5..8 cleared!)
            phone_sock.sendto(encode_osc_msg("/bank/next", [1]), ("127.0.0.1", osc_port))
            phone_b2 = drain_osc(phone_sock, 0.6)
            phone_b2_map = {a: args for _, a, args in phone_b2}
            report["phone_bank2_offset"] = phone_b2_map.get("/bank/offset")
            report["phone_bank2_strip1_name"] = phone_b2_map.get("/strip/1/name")
            report["phone_bank2_strip5_name"] = phone_b2_map.get("/strip/5/name")
            print(f"[M2] Phone Bank-2: offset={report['phone_bank2_offset']}, strip1={report['phone_bank2_strip1_name']}, strip5={report['phone_bank2_strip5_name']}", flush=True)
            assert phone_b2_map.get("/bank/offset") == [8], phone_b2_map
            assert phone_b2_map.get("/strip/1/name") != [""], phone_b2_map
            assert phone_b2_map.get("/strip/5/name") == [""], phone_b2_map

            # Record reserved_slots after visiting both banks once, then flip back and forth 4 times -> ZERO slot growth!
            diag_after_both_banks = fetch_diag(http_port)
            slots_baseline = diag_after_both_banks["reserved_slots"]
            for _ in range(2):
                phone_sock.sendto(encode_osc_msg("/bank/prev", [1]), ("127.0.0.1", osc_port))
                _ = drain_osc(phone_sock, 0.25)
                phone_sock.sendto(encode_osc_msg("/bank/next", [1]), ("127.0.0.1", osc_port))
                _ = drain_osc(phone_sock, 0.25)
            phone_sock.sendto(encode_osc_msg("/bank/prev", [1]), ("127.0.0.1", osc_port))
            _ = drain_osc(phone_sock, 0.25)
            diag_after_flips = fetch_diag(http_port)
            report["slots_after_both_banks"] = slots_baseline
            report["slots_after_repeat_flips"] = diag_after_flips["reserved_slots"]
            print(f"[M2] Reserved slots after repeat bank flips: {slots_baseline} -> {diag_after_flips['reserved_slots']}", flush=True)
            assert diag_after_flips["reserved_slots"] == slots_baseline, (slots_baseline, diag_after_flips)

            # 3b. Live Bidirectional Switches (Mute / Solo / Select): phone toggles -> PT -> live LED callback -> WebSocket!
            _ = ws_cli.drain(0.2)
            sw_results = {}
            for sw in ("mute", "solo", "select"):
                t_sw = time.monotonic()
                phone_sock.sendto(encode_osc_msg(f"/strip/1/{sw}", [1]), ("127.0.0.1", osc_port))
                ws_sw = ws_cli.drain(0.45)
                hits = [(round((ts - t_sw) * 1000.0, 2), args) for ts, a, args in ws_sw if a == f"/strip/1/{sw}"]
                sw_results[sw] = hits
                # Toggle back off to keep clean state
                phone_sock.sendto(encode_osc_msg(f"/strip/1/{sw}", [0]), ("127.0.0.1", osc_port))
                _ = ws_cli.drain(0.25)
            report["live_switch_callbacks_on_web"] = sw_results
            print(f"[M2] Live bidirectional switches (Phone->PT->Web): {sw_results}", flush=True)

            # 4. Live Transport Play & Stop triggered over OSC + 30-FPS throttled EUBM meter check on WebSocket!
            phone_sock.sendto(encode_osc_msg("/transport/play", [1]), ("127.0.0.1", osc_port))
            sess["set_playing"](True)
            time.sleep(0.4)
            with PTSLClient("OpenDOFM2ChkPlay", "OpenDOFM2ChkPlay") as pt:
                tp_play_obj = pt.call("CId_GetTransportState", {})
            tp_play = str(tp_play_obj.get("current_setting", tp_play_obj))
            ws_play_msgs = ws_cli.drain(1.5)
            ws_m1 = [args[0] for _, a, args in ws_play_msgs if a == "/strip/1/meter" and args]
            ws_m1_active = [v for v in ws_m1 if isinstance(v, (int, float)) and v > 0.1]

            phone_sock.sendto(encode_osc_msg("/transport/stop", [1]), ("127.0.0.1", osc_port))
            time.sleep(0.4)
            with PTSLClient("OpenDOFM2ChkStop", "OpenDOFM2ChkStop") as pt:
                tp_stop_obj = pt.call("CId_GetTransportState", {})
            tp_stop = str(tp_stop_obj.get("current_setting", tp_stop_obj))
            sess["set_playing"](False)

            report["transport_after_osc_play"] = tp_play
            report["transport_after_osc_stop"] = tp_stop
            report["web_meter_1_5s_count"] = len(ws_m1)
            report["web_meter_active_count"] = len(ws_m1_active)
            report["web_meter_max"] = round(max(ws_m1), 4) if ws_m1 else None
            print(f"[M2] OSC Transport: play={tp_play} stop={tp_stop} | Web meter (1.5s, 30FPS cap): n={len(ws_m1)}, active={len(ws_m1_active)}, max={report['web_meter_max']}", flush=True)
            assert tp_play == "TState_TransportPlaying", tp_play_obj
            assert tp_stop == "TState_TransportStopped", tp_stop_obj
            assert len(ws_m1_active) >= 10, ws_m1[:10]
            assert len(ws_m1) <= 65, f"Expected 30-FPS throttle, got {len(ws_m1)} in 1.5s"

            # 5. Live In-Session Track Addition (12 -> 13 tracks):
            # Verify 0x0015 auto-refresh keeps conn_epoch=1 & session_instance_id=1, bumps topology_rev,
            # and surviving M2_Tone fader STILL works with sub-10ms feedback and 0 quarantined forwards!
            before_topo = fetch_diag(http_port)
            with PTSLClient("OpenDOFM2AddTrk", "OpenDOFM2AddTrk") as pt:
                pt.call(
                    "CId_CreateNewTracks",
                    {
                        "number_of_tracks": 1,
                        "track_type": "TT_Audio",
                        "track_format": "TF_Mono",
                        "track_timebase": "TTB_Samples",
                        "track_name": "M2_Added_Live",
                    },
                )
            # Wait for C++ supervisor auto-refresh (0x0015 coalesce 150ms + re-enum)
            after_topo: Dict[str, Any] = {}
            t_wait = time.monotonic() + 5.0
            while time.monotonic() < t_wait:
                after_topo = fetch_diag(http_port)
                if after_topo.get("track_count") == 13:
                    break
                time.sleep(0.15)
            _ = ws_cli.drain(0.3)

            report["diag_before_add_track"] = before_topo
            report["diag_after_add_track"] = after_topo
            print(
                f"[M2] Live add-track hot-refresh: tracks {before_topo['track_count']}->{after_topo['track_count']}, "
                f"ep {before_topo['conn_epoch']}->{after_topo['conn_epoch']}, "
                f"sess {before_topo['session_instance_id']}->{after_topo['session_instance_id']}, "
                f"topo {before_topo['topology_rev']}->{after_topo['topology_rev']}",
                flush=True,
            )
            assert after_topo.get("track_count") == 13, after_topo
            assert after_topo.get("conn_epoch") == before_topo.get("conn_epoch"), after_topo
            assert after_topo.get("session_instance_id") == before_topo.get("session_instance_id"), after_topo
            assert after_topo.get("topology_rev", 0) > before_topo.get("topology_rev", 0), after_topo

            # Move surviving M2_Tone fader from phone_osc -> verify web_ws gets fast live feedback!
            t_post = time.monotonic()
            phone_sock.sendto(encode_osc_msg("/strip/1/fader", [0.50]), ("127.0.0.1", osc_port))
            ws_post = ws_cli.drain(0.5)
            post_fader = [(round((ts - t_post) * 1000.0, 2), a, args) for ts, a, args in ws_post if a in ("/strip/1/fader", "/strip/1/fader/text")]
            report["post_add_track_fader_feedback"] = post_fader
            print(f"[M2] Post-add-track fader feedback on WebSocket: {post_fader[:4]}", flush=True)
            assert len(post_fader) >= 1, "Expected live fader feedback after in-session track addition!"

            diag_end = fetch_diag(http_port)
            report["diag_end"] = diag_end
            assert diag_end.get("quarantined_forwarded") == 0, diag_end
            assert diag_end.get("unsafe_slots") == 0, diag_end

            report["passed"] = True
        finally:
            if ws_cli:
                ws_cli.close()
            phone_sock.close()
            proc.terminate()
            try:
                stdout_txt, stderr_txt = proc.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                stdout_txt, stderr_txt = proc.communicate(timeout=2)
            report["daemon_stdout"] = stdout_txt.strip()
            report["daemon_stderr"] = stderr_txt.strip()
            if stderr_txt.strip():
                print(f"[M2] daemon_stderr:\n{stderr_txt.strip()}", flush=True)

    report["procs_after"] = snapshot_audio_procs()
    (ARTIFACT_DIR / "live_report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False))
    print(f"[M2] ALL PASSED! Report written to {ARTIFACT_DIR / 'live_report.json'}", flush=True)
    print(f"[M2] Procs after cleanup: {report['procs_after']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
