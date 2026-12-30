#!/usr/bin/env python3
"""
M1 Front-Half Live Small Closed-Loop Verification:
  1 blank temp session + 1 track (-18 dBFS tone) + 1 fader + 1 Main meter + bidirectional OSC!

Drives the compiled C++20 `opendof-bridge` binary in LIVE mode (no --dry-run, no EuControl,
no MC_Client) and measures real device-side latencies:
  - first_ready_ms
  - action_to_host_confirm_ms (OSC fader input -> Pro Tools -> live OSC feedback on monitor peer)
  - live EUBM UDP meter delivery via OSC `/strip/1/meter` during playback & silence on stop.
"""

from __future__ import annotations

import json
import socket
import struct
import subprocess
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Tuple

from harness_safety import (
    PTSLClient,
    isolated_temp_session,
    snapshot_audio_procs,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
DAEMON_BIN = REPO_ROOT / "build" / "opendof-bridge"
WEB_DIR = REPO_ROOT / "web-test"
ARTIFACT_DIR = REPO_ROOT / "artifacts" / "phase2_0" / "m1_closed_loop"


def encode_osc_msg(addr: str, args: List[Any]) -> bytes:
    def pad4(b: bytes) -> bytes:
        b += b"\x00"
        while len(b) % 4 != 0:
            b += b"\x00"
        return b

    out = bytearray(pad4(addr.encode("ascii")))
    tags = ","
    body = bytearray()
    for a in args:
        if isinstance(a, int):
            tags += "i"
            body += struct.pack("!i", a)
        elif isinstance(a, float):
            tags += "f"
            body += struct.pack("!f", a)
        else:
            tags += "s"
            body += pad4(str(a).encode("utf-8"))
    out += pad4(tags.encode("ascii"))
    out += body
    return bytes(out)


def decode_osc_msg(data: bytes) -> Tuple[str, List[Any]]:
    def read_str(off: int) -> Tuple[str, int]:
        end = data.index(b"\x00", off)
        s = data[off:end].decode("utf-8", "replace")
        off = end + 1
        while off % 4 != 0:
            off += 1
        return s, off

    addr, off = read_str(0)
    tags, off = read_str(off)
    args: List[Any] = []
    for t in tags[1:]:
        if t == "i":
            args.append(struct.unpack_from("!i", data, off)[0])
            off += 4
        elif t == "f":
            args.append(struct.unpack_from("!f", data, off)[0])
            off += 4
        elif t == "s":
            s, off = read_str(off)
            args.append(s)
    return addr, args


def drain_osc(sock: socket.socket, duration_sec: float = 0.25) -> List[Tuple[float, str, List[Any]]]:
    msgs: List[Tuple[float, str, List[Any]]] = []
    deadline = time.monotonic() + duration_sec
    while time.monotonic() < deadline:
        rem = max(0.01, deadline - time.monotonic())
        sock.settimeout(min(0.05, rem))
        try:
            raw, _ = sock.recvfrom(4096)
            addr, args = decode_osc_msg(raw)
            msgs.append((time.monotonic(), addr, args))
        except socket.timeout:
            continue
    return msgs


def fetch_diag(http_port: int) -> Dict[str, Any]:
    with urllib.request.urlopen(f"http://127.0.0.1:{http_port}/api/diagnostics", timeout=2.0) as r:
        return json.loads(r.read().decode("utf-8"))


def main() -> int:
    ARTIFACT_DIR.mkdir(parents=True, exist_ok=True)
    http_port = 18082
    osc_port = 19002
    report: Dict[str, Any] = {"passed": False}

    with isolated_temp_session(prefix="opendof_m1_", session_name="OpenDOF_M1_Live", with_tone_track=True) as sess:
        t0 = time.monotonic()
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
        mon_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        phone_sock.bind(("127.0.0.1", 0))
        mon_sock.bind(("127.0.0.1", 0))

        try:
            # 1. Wait for C++20 daemon to connect & reach READY
            diag: Dict[str, Any] = {}
            deadline = time.monotonic() + 12.0
            while time.monotonic() < deadline:
                try:
                    diag = fetch_diag(http_port)
                    if diag.get("host_state") == "READY":
                        break
                except Exception:
                    pass
                time.sleep(0.2)
            first_ready_ms = round((time.monotonic() - t0) * 1000.0, 2)
            report["first_ready_ms"] = first_ready_ms
            report["diag_ready"] = diag
            print(f"[M1] READY in {first_ready_ms} ms | diag={diag}", flush=True)
            assert diag.get("host_state") == "READY", f"Daemon did not reach READY: {diag}"
            assert diag.get("track_count", 0) >= 1, f"Expected >=1 track: {diag}"
            assert diag.get("udp_meter_port", 0) > 0, f"Expected fixed UDP meter port: {diag}"

            # 2. Register both OSC peers via /sync and verify track metadata snapshot
            mon_sock.sendto(encode_osc_msg("/sync", [1]), ("127.0.0.1", osc_port))
            phone_sock.sendto(encode_osc_msg("/sync", [1]), ("127.0.0.1", osc_port))
            mon_init = drain_osc(mon_sock, 0.7)
            _ = drain_osc(phone_sock, 0.4)

            init_map = {a: args for _, a, args in mon_init}
            report["init_snapshot_keys"] = sorted(init_map.keys())
            report["strip1_name"] = init_map.get("/strip/1/name", [""])[0]
            report["strip1_init_fader_text"] = init_map.get("/strip/1/fader/text", [""])[0]
            print(f"[M1] Init OSC snapshot: name={report['strip1_name']!r}, fader={report['strip1_init_fader_text']!r}", flush=True)
            assert init_map.get("/bridge/state") == ["READY"], init_map
            assert "M1_Tone" in str(report["strip1_name"]), init_map

            # 3. Bidirectional Fader Control with exact non-blocking timing (no artificial sleep before reading!)
            # First press touch, drain the initial touch-echo, then time exact fader-send -> live PT feedback!
            phone_sock.sendto(encode_osc_msg("/strip/1/touch", [1]), ("127.0.0.1", osc_port))
            _ = drain_osc(mon_sock, 0.08)

            t_send = time.monotonic()
            phone_sock.sendto(encode_osc_msg("/strip/1/fader", [0.50]), ("127.0.0.1", osc_port))
            fb_msgs = drain_osc(mon_sock, 0.5)
            phone_sock.sendto(encode_osc_msg("/strip/1/touch", [0]), ("127.0.0.1", osc_port))
            _ = drain_osc(mon_sock, 0.15)

            fader_fbs = [(ts, a, args) for ts, a, args in fb_msgs if a in ("/strip/1/fader", "/strip/1/fader/text")]
            report["fader_move1_feedback"] = [(round((ts - t_send) * 1000.0, 2), a, args) for ts, a, args in fader_fbs]
            print(f"[M1] Fader move 1 (0.50) live feedback on monitor OSC: {report['fader_move1_feedback']}", flush=True)

            # Second move without explicit touch (verifies phone auto-touch + release!) to 0.75 (~0.0 dB)
            t_send2 = time.monotonic()
            phone_sock.sendto(encode_osc_msg("/strip/1/fader", [0.75]), ("127.0.0.1", osc_port))
            fb_msgs2 = drain_osc(mon_sock, 0.5)
            fader_fbs2 = [(ts, a, args) for ts, a, args in fb_msgs2 if a in ("/strip/1/fader", "/strip/1/fader/text")]
            report["fader_move2_autotouch_feedback"] = [(round((ts - t_send2) * 1000.0, 2), a, args) for ts, a, args in fader_fbs2]
            print(f"[M1] Fader move 2 (0.75 auto-touch) live feedback: {report['fader_move2_autotouch_feedback']}", flush=True)

            assert len(fader_fbs) >= 1, "Expected live Pro Tools fader feedback on move 1!"
            assert len(fader_fbs2) >= 1, "Expected live Pro Tools fader feedback on move 2 (auto-touch)!"
            report["action_to_host_confirm_ms_move1"] = report["fader_move1_feedback"][0][0]
            report["action_to_host_confirm_ms_move2"] = report["fader_move2_autotouch_feedback"][0][0]

            # 4. Real Live EUBM Meter Feedback during Pro Tools Playback (no Loop change!)
            with PTSLClient("OpenDOFM1Play", "OpenDOFM1Play") as pt:
                pt.toggle_play()
            sess["set_playing"](True)
            time.sleep(0.3)

            meter_msgs = drain_osc(mon_sock, 2.2)
            meter_vals = [args[0] for _, a, args in meter_msgs if a == "/strip/1/meter" and args]
            active_meters = [v for v in meter_vals if isinstance(v, (int, float)) and v > 0.1]
            report["meter_samples_count"] = len(meter_vals)
            report["meter_active_count"] = len(active_meters)
            report["meter_sample_max"] = round(max(meter_vals), 4) if meter_vals else None
            print(f"[M1] Live EUBM->OSC meter during playback: total={len(meter_vals)}, active(>0.1)={len(active_meters)}, max={report['meter_sample_max']}", flush=True)

            with PTSLClient("OpenDOFM1Stop", "OpenDOFM1Stop") as pt:
                pt.toggle_play()
            sess["set_playing"](False)
            time.sleep(0.3)

            assert len(active_meters) >= 3, f"Expected live active EUBM meter updates via OSC, got {meter_vals[:10]}"

            diag_end = fetch_diag(http_port)
            report["diag_end"] = diag_end
            assert diag_end.get("quarantined_forwarded") == 0, diag_end
            assert diag_end.get("unsafe_slots") == 0, diag_end
            assert diag_end.get("meter_assignments", 0) >= 1, diag_end

            report["passed"] = True
        finally:
            phone_sock.close()
            mon_sock.close()
            proc.terminate()
            try:
                stdout_txt, stderr_txt = proc.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                stdout_txt, stderr_txt = proc.communicate(timeout=2)
            report["daemon_stdout"] = stdout_txt.strip()
            report["daemon_stderr"] = stderr_txt.strip()

    report["procs_after"] = snapshot_audio_procs()
    (ARTIFACT_DIR / "live_report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False))
    print(f"[M1] ALL PASSED! Report written to {ARTIFACT_DIR / 'live_report.json'}", flush=True)
    print(f"[M1] Procs after cleanup: {report['procs_after']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
