#!/usr/bin/env python3
"""
open-ptcon 35-Minute High-Frequency Automated Endurance & Stress Test.

Safety (P1-4):
  - Refuses to start if EuControl / MC_Client are running (Avid S1 must be disconnected).
  - Refuses to start if ANY Pro Tools session is open (protects real studio mixes).
  - Operates exclusively on isolated temporary sessions inside tempfile.mkdtemp().
  - Always stops playback, verifies exact session path before save_on_close=False,
    confirms PT_NoOpenedSession before deleting ONLY this run's temp directory.
  - Never touches protools-mcp, MCP_Test_Lab.ptx, or Pro Tools global Loop mode.

Stress Workload (35 minutes default, configurable via --duration-sec):
  1. High-frequency dual Virtual SSL UF8 CoreMIDI 14-bit fader sweeps (Touch->Move->Release)
     + V-Pot + Mute/Solo toggles (~40 Hz combined MIDI stream).
  2. Concurrent multi-client OSC UDP high-frequency fader/pan/switch/Attention storm (~35 Hz).
  3. Live Pro Tools playback of 180s -18 dBFS tone track driving continuous EUBM UDP ->
     CoreMIDI 0xD0 meter frames (rewound via PTSL every ~140s without touching Loop mode).
  4. Periodic macro-cycle torture every 180s:
     - 20-hop rapid Bank/Nudge churn across 4 banks (32+ tracks) verifying slot reuse.
     - Live +2 tracks hot-creation via PTSL (0x0015 topology hot-refresh under load).
     - Live CoreMIDI resync + MCU 0x01->0x02 re-handshake under load.
     - Mid-soak Same-GUID Clone Session Switch (Session A <-> Session B).
  5. Every 15s telemetry checkpoint: RSS memory (KB), CPU %, open FDs, dns-sd count (must be 0),
     host_state, unsafe_slots (must be 0), quarantined_forwarded (must be 0), reserved_slots,
     P1-3 latency percentiles (action_to_host_confirm_ms & host_auto_to_device_rx_ms).
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import wave
from pathlib import Path
from typing import Any, Dict, List, Optional

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tests" / "live"))
import harness_safety as hs  # noqa: E402

_spec = importlib.util.spec_from_file_location(
    "vuf8", str(REPO_ROOT / "tests" / "live" / "virtual_uf8_tester.py")
)
vuf8 = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(vuf8)


def http_json(port: int, path: str, payload: Any = None, timeout: float = 5.0) -> Any:
    url = f"http://127.0.0.1:{port}{path}"
    if payload is not None:
        data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(
            url, data=data, headers={"Content-Type": "application/json"}, method="POST"
        )
    else:
        req = urllib.request.Request(url)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def encode_osc(addr: str, args: List[Any]) -> bytes:
    def pad4(b: bytes) -> bytes:
        b += b"\x00"
        while len(b) % 4 != 0:
            b += b"\x00"
        return b

    tags = ","
    body = bytearray()
    for a in args:
        if isinstance(a, int):
            tags += "i"
            body += struct.pack(">i", a)
        elif isinstance(a, float):
            tags += "f"
            body += struct.pack(">f", a)
        else:
            tags += "s"
            body += pad4(str(a).encode("utf-8"))
    return pad4(addr.encode("utf-8")) + pad4(tags.encode("ascii")) + bytes(body)


def send_osc(sock: socket.socket, port: int, addr: str, args: List[Any]) -> None:
    sock.sendto(encode_osc(addr, args), ("127.0.0.1", port))


def generate_long_sine_wav(
    path: Path, *, duration_sec: float = 180.0, freq_hz: float = 1000.0, dbfs: float = -18.0, sample_rate: int = 48000
) -> Path:
    """Fast generation of a long 1 kHz sine wave (repeats exact 1-second cycle)."""
    amp = 10.0 ** (dbfs / 20.0)
    one_sec = bytearray()
    for i in range(sample_rate):
        val = int(round(32767.0 * amp * math.sin(2.0 * math.pi * freq_hz * i / sample_rate)))
        one_sec += struct.pack("<h", max(-32768, min(32767, val)))
    one_sec_bytes = bytes(one_sec)
    whole_secs = int(duration_sec)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        for _ in range(whole_secs):
            wf.writeframes(one_sec_bytes)
    return path


def wait_ready(http_port: int, min_tracks: int = 1, timeout_s: float = 30.0) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < deadline:
        try:
            d = http_json(http_port, "/api/v1/diagnostics", timeout=2.0)
            last = d
            if d.get("host_state") == "READY" and d.get("track_count", 0) >= min_tracks:
                return d
        except Exception:
            pass
        time.sleep(0.25)
    raise RuntimeError(f"Bridge did not reach READY with >={min_tracks} tracks! last={last}")


def sample_proc_stats(pid: int) -> Dict[str, Any]:
    rss_kb = 0
    cpu_pct = 0.0
    fd_count = 0
    try:
        ps_out = subprocess.check_output(
            ["ps", "-o", "rss=,%cpu=", "-p", str(pid)], text=True
        ).strip()
        if ps_out:
            parts = ps_out.split()
            rss_kb = int(parts[0])
            cpu_pct = float(parts[1])
    except Exception:
        pass
    try:
        lsof_out = subprocess.check_output(
            ["lsof", "-n", "-P", "-p", str(pid)], text=True, stderr=subprocess.DEVNULL
        )
        fd_count = max(0, len(lsof_out.splitlines()) - 1)
    except Exception:
        pass
    dns_sd_out = subprocess.run(
        ["pgrep", "-fl", "dns-sd"], capture_output=True, text=True
    ).stdout.strip()
    return {
        "rss_kb": rss_kb,
        "rss_mb": round(rss_kb / 1024.0, 2),
        "cpu_pct": cpu_pct,
        "fd_count": fd_count,
        "dns_sd_procs": 0 if not dns_sd_out else len(dns_sd_out.splitlines()),
    }


def ptsl_ensure_stopped() -> None:
    try:
        with hs.PTSLClient("OpenDOFSoakStop", "OpenDOFSoakStop") as pt:
            st = pt.call("CId_GetTransportState", {})
            if isinstance(st, dict) and st.get("current_setting") == "TState_TransportPlaying":
                pt.toggle_play()
                time.sleep(0.35)
    except Exception:
        pass


def ptsl_rewind_and_play(start_time: Optional[str] = None) -> None:
    with hs.PTSLClient("OpenDOFSoakPlay", "OpenDOFSoakPlay") as pt:
        st = pt.call("CId_GetTransportState", {})
        if isinstance(st, dict) and st.get("current_setting") == "TState_TransportPlaying":
            pt.toggle_play()
            time.sleep(0.25)
        if start_time:
            try:
                pt.set_timeline_selection(in_time=start_time, out_time=start_time, play_start_time=start_time)
            except Exception:
                pass
        time.sleep(0.15)
        pt.toggle_play()


def main() -> int:
    parser = argparse.ArgumentParser(description="open-ptcon 35-Minute High-Frequency Stress Test")
    parser.add_argument("--duration-sec", type=int, default=2100, help="Total stress duration in seconds (default: 2100 = 35m)")
    parser.add_argument("--report-path", type=str, default=str(Path(tempfile.gettempdir()) / "open_ptcon_soak_35m_report.json"))
    parser.add_argument("--http-port", type=int, default=18299)
    parser.add_argument("--osc-port", type=int, default=19299)
    args = parser.parse_args()

    def log(msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        print(f"[{ts}] {msg}", flush=True)

    # P1-4 strict safety preconditions
    log("Checking P1-4 safety preconditions (EuControl/S1 disconnected, PT_NoOpenedSession, protools-mcp clean)...")
    hs.assert_eucon_daemons_stopped()
    hs.assert_no_open_session()
    sha_before = hs.sha256_file(hs.MCP_TEST_LAB_PTX) if hs.MCP_TEST_LAB_PTX.exists() else ""
    if not hs.protools_mcp_git_clean():
        raise RuntimeError("protools-mcp git working tree is dirty before run!")

    temp_root: Optional[Path] = None
    open_ptx: Optional[Path] = None
    bridge_proc: Optional[subprocess.Popen] = None
    bridge_log_file = None
    session_start_time: Optional[str] = None
    stop_event = threading.Event()
    pause_workers = threading.Event()  # set during session switch to avoid expected transient drops

    stats = {
        "midi_fader_msgs": 0,
        "midi_button_msgs": 0,
        "osc_fader_msgs": 0,
        "osc_pan_msgs": 0,
        "osc_switch_msgs": 0,
        "osc_attention_msgs": 0,
        "bank_nudge_hops": 0,
        "tracks_added_live": 0,
        "midi_resyncs": 0,
        "session_switches": 0,
        "transport_rewinds": 0,
        "worker_errors": [],
    }
    stats_lock = threading.Lock()
    checkpoints: List[Dict[str, Any]] = []
    anomalies: List[str] = []

    report: Dict[str, Any] = {
        "started_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "target_duration_sec": args.duration_sec,
        "passed": False,
        "anomalies": anomalies,
        "stats": stats,
        "checkpoints": checkpoints,
    }

    try:
        temp_root = Path(tempfile.mkdtemp(prefix="opendof_soak35m_"))
        sess_a_dir = temp_root / "SessionA"
        sess_a_dir.mkdir(parents=True, exist_ok=True)
        sess_b_dir = temp_root / "SessionB"
        sess_b_dir.mkdir(parents=True, exist_ok=True)

        log("Creating isolated temp Pro Tools session (32 tracks + 180s -18 dBFS tone track)...")
        wav_path = generate_long_sine_wav(temp_root / "SoakTone_180s.wav", duration_sec=180.0, dbfs=-18.0)

        with hs.PTSLClient("OpenDOFSoakSetup", "OpenDOFSoakSetup") as pt:
            pt.create_session("OpenDOF_Soak35m_A", str(sess_a_dir), io_settings="Last Used")
            time.sleep(0.8)
            open_ptx = Path(pt.get_session_info().get("session_path", "")).resolve()
            assert temp_root.resolve() in open_ptx.parents, f"Session outside temp root: {open_ptx}"

            pt.import_audio_files(
                [str(wav_path)],
                location="ML_SessionStart",
                destination="MD_NewTrack",
                audio_operations="AOperations_CopyAudio",
            )
            time.sleep(0.8)
            try:
                tl = pt.call("CId_GetTimelineSelection", {})
                if isinstance(tl, dict) and tl.get("in_time"):
                    session_start_time = str(tl["in_time"])
            except Exception:
                session_start_time = None
            pt.call(
                "CId_CreateNewTracks",
                {
                    "number_of_tracks": 31,
                    "track_type": "TT_Audio",
                    "track_format": "TF_Mono",
                    "track_timebase": "TTB_Samples",
                    "track_name": "Soak_Trk",
                },
            )
            time.sleep(1.2)
            pt.call("CId_SaveSession", {})
            time.sleep(0.6)

        sess_a_ptx = open_ptx
        shutil.copytree(sess_a_dir / "OpenDOF_Soak35m_A", sess_b_dir / "OpenDOF_Soak35m_Clone")
        sess_b_ptx = (sess_b_dir / "OpenDOF_Soak35m_Clone" / "OpenDOF_Soak35m_A.ptx").resolve()
        assert sess_b_ptx.exists(), f"Clone ptx missing: {sess_b_ptx}"

        log("Launching opendof-bridge --headless (2x Virtual UF8 CoreMIDI + OSC + HTTP)...")
        t_boot = time.monotonic()
        bridge_log_path = Path(args.report_path).with_suffix(".bridge.log")
        bridge_log_file = open(bridge_log_path, "w", encoding="utf-8")
        bridge_proc = subprocess.Popen(
            [
                str(REPO_ROOT / "build" / "opendof-bridge"),
                "--headless",
                "--midi-virtual-count", "2",
                "--osc-port", str(args.osc_port),
                "--http-port", str(args.http_port),
                "--profiles-dir", str(REPO_ROOT / "profiles"),
                "--coexistence", "standalone",
            ],
            stdout=bridge_log_file,
            stderr=subprocess.STDOUT,
            text=True,
        )

        diag0 = wait_ready(args.http_port, min_tracks=32, timeout_s=30.0)
        boot_s = time.monotonic() - t_boot
        time.sleep(3.0)  # let initial background sync of 32 tracks finish
        log(f"Bridge READY in {boot_s:.2f}s | pid={bridge_proc.pid} | tracks={diag0['track_count']} | session='{diag0['session_name']}'")

        # Attach 2 Virtual SSL UF8 CoreMIDI controllers
        u1 = vuf8.VirtualUF8("open-ptcon MCU 1", "soak-uf8-1")
        u2 = vuf8.VirtualUF8("open-ptcon MCU 2", "soak-uf8-2")
        u1.send_handshake_query(0x14)
        u2.send_handshake_query(0x15)
        time.sleep(0.8)
        assert u1.handshake_replies >= 1 and u2.handshake_replies >= 1, "Missing MCU 0x02 handshake reply"

        # Start live audio playback for continuous EUBM metering
        ptsl_rewind_and_play(session_start_time)
        last_rewind_t = time.monotonic()
        with stats_lock:
            stats["transport_rewinds"] += 1

        # High-frequency MIDI worker (~40 Hz combined across Unit 1 & Unit 2)
        def midi_worker() -> None:
            phase = 0.0
            step = 0
            touched = False
            try:
                while not stop_event.is_set():
                    if pause_workers.is_set():
                        if touched:
                            for ch in range(8):
                                u1.send([0x90, 0x68 + ch, 0x00])
                                u2.send([0x90, 0x68 + ch, 0x00])
                            touched = False
                        time.sleep(0.1)
                        continue

                    ch = step % 8
                    unit = u1 if ((step // 8) % 2 == 0) else u2
                    if step % 64 == 0:
                        # Periodic clean touch-release cycle so touch-timeout logic & automation states both get exercised
                        for c in range(8):
                            u1.send([0x90, 0x68 + c, 0x00])
                            u2.send([0x90, 0x68 + c, 0x00])
                        touched = False
                        time.sleep(0.03)

                    if not touched:
                        for c in range(8):
                            u1.send([0x90, 0x68 + c, 0x7F])
                            u2.send([0x90, 0x68 + c, 0x7F])
                        touched = True

                    # Smooth 14-bit sine sweep; keep Unit 1 ch 0 (tone track) in hot [0.48..0.82] range for continuous EUBM meters
                    if unit is u1 and ch == 0:
                        norm = 0.65 + 0.16 * math.sin(phase)
                    else:
                        norm = 0.5 + 0.35 * math.sin(phase + ch * 0.7)
                    val14 = max(0, min(16383, int(norm * 16383)))
                    lsb = val14 & 0x7F
                    msb = (val14 >> 7) & 0x7F
                    unit.send([0xE0 | ch, lsb, msb])

                    # Occasional V-Pot rotation + Mute/Select click
                    if step % 15 == 0:
                        v_byte = 0x01 if ((step // 15) % 2 == 0) else 0x41
                        unit.send([0xB0, 0x10 + ch, v_byte])
                        with stats_lock:
                            stats["midi_button_msgs"] += 1
                    if step % 40 == 0:
                        # Mute press & release on ch 3..7 (keep ch 0 tone track unmuted!)
                        m_ch = 2 + (step // 40) % 6
                        unit.send([0x90, 0x10 + m_ch, 0x7F])
                        unit.send([0x90, 0x10 + m_ch, 0x00])
                        with stats_lock:
                            stats["midi_button_msgs"] += 2

                    with stats_lock:
                        stats["midi_fader_msgs"] += 1

                    phase += 0.14
                    step += 1
                    time.sleep(0.025)  # ~40 Hz
            except Exception as exc:
                with stats_lock:
                    stats["worker_errors"].append(f"midi_worker: {exc}")
            finally:
                try:
                    for c in range(8):
                        u1.send([0x90, 0x68 + c, 0x00])
                        u2.send([0x90, 0x68 + c, 0x00])
                except Exception:
                    pass

        # High-frequency OSC worker (~35 Hz across fader, pan, switches, Attention)
        def osc_worker() -> None:
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.bind(("127.0.0.1", 0))
            send_osc(sock, args.osc_port, "/sync", [1])
            step = 0
            try:
                while not stop_event.is_set():
                    if pause_workers.is_set():
                        time.sleep(0.1)
                        continue

                    strip = 2 + (step % 7)  # strips 2..8 (avoid muting strip 1 tone track)
                    val = 0.5 + 0.32 * math.cos(step * 0.11 + strip)
                    send_osc(sock, args.osc_port, f"/strip/{strip}/touch", [1])
                    send_osc(sock, args.osc_port, f"/strip/{strip}/fader", [float(val)])
                    if step % 4 == 3:
                        send_osc(sock, args.osc_port, f"/strip/{strip}/touch", [0])
                    with stats_lock:
                        stats["osc_fader_msgs"] += 1

                    if step % 3 == 0:
                        pan_val = 0.5 + 0.45 * math.sin(step * 0.09)
                        send_osc(sock, args.osc_port, f"/strip/{strip}/pan", [float(pan_val)])
                        with stats_lock:
                            stats["osc_pan_msgs"] += 1

                    if step % 17 == 0:
                        bit = (step // 17) % 2
                        send_osc(sock, args.osc_port, f"/strip/{strip}/mute", [int(bit)])
                        send_osc(sock, args.osc_port, f"/strip/{strip}/input_mon", [int(bit)])
                        with stats_lock:
                            stats["osc_switch_msgs"] += 2

                    if step % 53 == 0:
                        send_osc(sock, args.osc_port, f"/strip/{strip}/attention", [1])
                        with stats_lock:
                            stats["osc_attention_msgs"] += 1

                    step += 1
                    time.sleep(0.028)  # ~35 Hz
            except Exception as exc:
                with stats_lock:
                    stats["worker_errors"].append(f"osc_worker: {exc}")
            finally:
                sock.close()

        t_midi = threading.Thread(target=midi_worker, daemon=True)
        t_osc = threading.Thread(target=osc_worker, daemon=True)
        t_midi.start()
        t_osc.start()

        start_mono = time.monotonic()
        end_mono = start_mono + args.duration_sec
        next_ckpt_t = start_mono + 15.0
        next_macro_t = start_mono + 180.0
        macro_cycle = 0
        baseline_rss_mb: Optional[float] = None
        baseline_fds: Optional[int] = None
        prev_u1_meters = u1.meter_rx_count
        zero_meter_streak = 0
        osc_ctrl_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        osc_ctrl_sock.bind(("127.0.0.1", 0))

        log(f"=== STRESS MAIN LOOP STARTED (target={args.duration_sec}s / {args.duration_sec/60.0:.1f} min) ===")

        while time.monotonic() < end_mono:
            now = time.monotonic()
            elapsed = now - start_mono

            # Check bridge process alive
            if bridge_proc.poll() is not None:
                anomalies.append(f"Bridge exited prematurely at t={elapsed:.1f}s with code {bridge_proc.returncode}")
                break

            # Keep 180s tone track playing continuously (rewind every 140s without touching Loop mode)
            if (now - last_rewind_t) >= 140.0 and not pause_workers.is_set():
                try:
                    ptsl_rewind_and_play(session_start_time)
                    last_rewind_t = time.monotonic()
                    with stats_lock:
                        stats["transport_rewinds"] += 1
                except Exception as exc:
                    anomalies.append(f"Transport rewind failed at t={elapsed:.1f}s: {exc}")

            # 15-second telemetry checkpoint
            if now >= next_ckpt_t:
                next_ckpt_t = now + 15.0
                try:
                    diag = http_json(args.http_port, "/api/v1/diagnostics", timeout=4.0)
                    pstat = sample_proc_stats(bridge_proc.pid)
                    m_confirm = diag.get("metrics", {}).get("action_to_host_confirm_ms", {})
                    m_devrx = diag.get("metrics", {}).get("host_auto_to_device_rx_ms", {})

                    cur_meters = u1.meter_rx_count
                    delta_meters = cur_meters - prev_u1_meters
                    prev_u1_meters = cur_meters

                    if elapsed >= 90.0 and baseline_rss_mb is None:
                        baseline_rss_mb = pstat["rss_mb"]
                        baseline_fds = pstat["fd_count"]

                    with stats_lock:
                        st_snap = dict(stats)
                        total_ops = (
                            st_snap["midi_fader_msgs"]
                            + st_snap["midi_button_msgs"]
                            + st_snap["osc_fader_msgs"]
                            + st_snap["osc_pan_msgs"]
                            + st_snap["osc_switch_msgs"]
                            + st_snap["osc_attention_msgs"]
                        )

                    ckpt = {
                        "t_sec": round(elapsed, 1),
                        "host_state": diag.get("host_state"),
                        "tracks": diag.get("track_count"),
                        "sess_id": diag.get("session_instance_id"),
                        "topo_rev": diag.get("topology_rev"),
                        "reserved_slots": diag.get("reserved_slots"),
                        "unsafe_slots": diag.get("unsafe_slots"),
                        "quarantined": diag.get("quarantined_forwarded"),
                        "rss_mb": pstat["rss_mb"],
                        "cpu_pct": pstat["cpu_pct"],
                        "fd_count": pstat["fd_count"],
                        "dns_sd_procs": pstat["dns_sd_procs"],
                        "confirm_p50_ms": m_confirm.get("p50", 0),
                        "confirm_p95_ms": m_confirm.get("p95", 0),
                        "devrx_p50_ms": m_devrx.get("p50", 0),
                        "devrx_p95_ms": m_devrx.get("p95", 0),
                        "delta_meters": delta_meters,
                        "total_meters_u1": cur_meters,
                        "total_ops": total_ops,
                    }
                    checkpoints.append(ckpt)

                    # Strict live health assertions
                    if diag.get("unsafe_slots", 0) != 0:
                        anomalies.append(f"t={elapsed:.0f}s: unsafe_slots={diag['unsafe_slots']}")
                    if diag.get("quarantined_forwarded", 0) != 0:
                        anomalies.append(f"t={elapsed:.0f}s: quarantined={diag['quarantined_forwarded']}")
                    if pstat["dns_sd_procs"] != 0:
                        anomalies.append(f"t={elapsed:.0f}s: unexpected dns-sd procs={pstat['dns_sd_procs']}")
                    if delta_meters == 0 and not pause_workers.is_set():
                        zero_meter_streak += 1
                        if zero_meter_streak >= 3:
                            anomalies.append(f"t={elapsed:.0f}s: EUBM->CoreMIDI meters stalled for 3 consecutive checkpoints")
                    else:
                        zero_meter_streak = 0

                    # Print concise live status every checkpoint
                    log(
                        f"CKPT t={elapsed/60.0:5.2f}m | state={ckpt['host_state']} trk={ckpt['tracks']} "
                        f"slots={ckpt['reserved_slots']} unsafe={ckpt['unsafe_slots']} | "
                        f"RSS={ckpt['rss_mb']:.2f}MB FD={ckpt['fd_count']} CPU={ckpt['cpu_pct']:.1f}% | "
                        f"lat p50/p95={ckpt['confirm_p50_ms']:.1f}/{ckpt['confirm_p95_ms']:.1f}ms | "
                        f"meters(+{delta_meters}) ops={total_ops}"
                    )

                    # Flush intermediate report JSON so progress is always visible on disk
                    report["elapsed_sec"] = round(elapsed, 1)
                    report["baseline_rss_mb"] = baseline_rss_mb
                    report["baseline_fds"] = baseline_fds
                    Path(args.report_path).write_text(json.dumps(report, indent=2, ensure_ascii=False))
                except Exception as exc:
                    anomalies.append(f"Checkpoint error at t={elapsed:.1f}s: {exc}")

            # 3-minute Macro-Cycle Torture
            if now >= next_macro_t and (end_mono - now) > 45.0:
                next_macro_t = now + 180.0
                macro_cycle += 1
                log(f"--- MACRO CYCLE #{macro_cycle} (t={elapsed/60.0:.2f}m) ---")

                # A) 20-hop rapid Bank/Nudge churn across both OSC and MCU
                for hop in range(10):
                    # MCU Bank Right / Nudge Right
                    u1.send([0x90, 0x2F, 0x7F])
                    u1.send([0x90, 0x2F, 0x00])
                    send_osc(osc_ctrl_sock, args.osc_port, "/bank/nudge_right", [1])
                    time.sleep(0.08)
                for hop in range(10):
                    u1.send([0x90, 0x2E, 0x7F])
                    u1.send([0x90, 0x2E, 0x00])
                    send_osc(osc_ctrl_sock, args.osc_port, "/bank/nudge_left", [1])
                    time.sleep(0.08)
                with stats_lock:
                    stats["bank_nudge_hops"] += 20

                # B) Even cycles: live +2 tracks hot-creation via PTSL (0x0015 refresh under load)
                if macro_cycle in (2, 4, 6, 8, 10):
                    try:
                        diag_before = http_json(args.http_port, "/api/v1/diagnostics")
                        n_before = diag_before["track_count"]
                        with hs.PTSLClient("OpenDOFSoakAddTrk", "OpenDOFSoakAddTrk") as pt:
                            pt.call(
                                "CId_CreateNewTracks",
                                {
                                    "number_of_tracks": 2,
                                    "track_type": "TT_Audio",
                                    "track_format": "TF_Mono",
                                    "track_timebase": "TTB_Samples",
                                    "track_name": f"Hot_{macro_cycle}",
                                },
                            )
                        diag_after = wait_ready(args.http_port, min_tracks=n_before + 2, timeout_s=15.0)
                        with stats_lock:
                            stats["tracks_added_live"] += 2
                        log(f"  [LIVE TOPOLOGY] Added +2 tracks -> {n_before}->{diag_after['track_count']} | unsafe={diag_after['unsafe_slots']}")
                    except Exception as exc:
                        anomalies.append(f"Cycle {macro_cycle} live add-tracks failed: {exc}")

                # C) Every 3rd cycle: live MIDI resync + MCU re-handshake under load
                if macro_cycle % 3 == 0:
                    try:
                        http_json(args.http_port, "/api/v1/midi/resync", {"port_name": "open-ptcon MCU 1"})
                        http_json(args.http_port, "/api/v1/midi/resync", {"port_name": "open-ptcon MCU 2"})
                        u1.send_handshake_query(0x14)
                        u2.send_handshake_query(0x15)
                        with stats_lock:
                            stats["midi_resyncs"] += 2
                        log("  [MIDI RESYNC] Triggered live resync + 0x01->0x02 re-handshake on both UF8 units")
                    except Exception as exc:
                        anomalies.append(f"Cycle {macro_cycle} MIDI resync failed: {exc}")

                # D) Cycles 5 & 10: Same-GUID Clone Session Switch (Session A <-> Session B)
                if macro_cycle in (5, 10):
                    try:
                        pause_workers.set()
                        time.sleep(0.4)
                        ptsl_ensure_stopped()
                        diag_pre = http_json(args.http_port, "/api/v1/diagnostics")
                        sess_id_pre = diag_pre["session_instance_id"]
                        target_ptx = sess_b_ptx if open_ptx == sess_a_ptx else sess_a_ptx
                        log(f"  [SESSION SWITCH] Switching {open_ptx.name} -> {target_ptx.parent.name}/{target_ptx.name}...")
                        with hs.PTSLClient("OpenDOFSoakSwitch", "OpenDOFSoakSwitch") as pt:
                            cur = Path(pt.get_session_info().get("session_path", "")).resolve()
                            assert cur == open_ptx.resolve(), f"Unexpected session before switch: {cur}"
                            pt.close_session(save_on_close=False)
                        time.sleep(1.5)
                        hs.assert_no_open_session(retries=12, delay=0.5)
                        with hs.PTSLClient("OpenDOFSoakOpen", "OpenDOFSoakOpen") as pt:
                            pt.open_session(str(target_ptx))
                            time.sleep(1.2)
                            open_ptx = Path(pt.get_session_info().get("session_path", "")).resolve()
                        diag_post = wait_ready(args.http_port, min_tracks=32, timeout_s=25.0)
                        if diag_post["session_instance_id"] <= sess_id_pre:
                            anomalies.append(
                                f"Cycle {macro_cycle}: session_instance_id did not increment ({sess_id_pre}->{diag_post['session_instance_id']})"
                            )
                        ptsl_rewind_and_play(session_start_time)
                        last_rewind_t = time.monotonic()
                        with stats_lock:
                            stats["session_switches"] += 1
                            stats["transport_rewinds"] += 1
                        pause_workers.clear()
                        log(f"  [SESSION SWITCH OK] sess_id {sess_id_pre}->{diag_post['session_instance_id']} | tracks={diag_post['track_count']} | unsafe={diag_post['unsafe_slots']}")
                    except Exception as exc:
                        pause_workers.clear()
                        anomalies.append(f"Cycle {macro_cycle} session switch failed: {exc}")

            time.sleep(0.25)

        # Stop load workers cleanly
        stop_event.set()
        t_midi.join(timeout=5.0)
        t_osc.join(timeout=5.0)
        osc_ctrl_sock.close()

        # Final health & leak check BEFORE stopping bridge
        final_diag = http_json(args.http_port, "/api/v1/diagnostics", timeout=5.0)
        final_pstat = sample_proc_stats(bridge_proc.pid)
        rss_delta_mb = round(final_pstat["rss_mb"] - (baseline_rss_mb or final_pstat["rss_mb"]), 2)
        fd_delta = final_pstat["fd_count"] - (baseline_fds or final_pstat["fd_count"])

        if rss_delta_mb > 25.0:
            anomalies.append(f"RSS memory grew by +{rss_delta_mb} MB (baseline={baseline_rss_mb} MB -> final={final_pstat['rss_mb']} MB)")
        if fd_delta > 15:
            anomalies.append(f"Open FD count grew by +{fd_delta} (baseline={baseline_fds} -> final={final_pstat['fd_count']})")
        if final_diag.get("unsafe_slots", 0) != 0:
            anomalies.append(f"Final unsafe_slots={final_diag['unsafe_slots']}")
        if final_diag.get("quarantined_forwarded", 0) != 0:
            anomalies.append(f"Final quarantined_forwarded={final_diag['quarantined_forwarded']}")
        if stats["worker_errors"]:
            anomalies.append(f"Worker errors: {stats['worker_errors']}")

        # Graceful SIGTERM teardown check
        t_stop = time.monotonic()
        bridge_proc.terminate()
        try:
            rc = bridge_proc.wait(timeout=5.0)
            stop_s = round(time.monotonic() - t_stop, 2)
        except subprocess.TimeoutExpired:
            bridge_proc.kill()
            bridge_proc.wait()
            rc = -9
            stop_s = 5.0
            anomalies.append("Bridge did not exit within 5s on SIGTERM (had to SIGKILL)")
        bridge_proc = None
        bridge_log_file.close()

        time.sleep(0.5)
        lingering_dns = subprocess.run(["pgrep", "-fl", "dns-sd"], capture_output=True, text=True).stdout.strip()
        if lingering_dns:
            anomalies.append(f"Lingering dns-sd processes after shutdown: {lingering_dns}")

        report["finished_at"] = time.strftime("%Y-%m-%d %H:%M:%S")
        report["elapsed_sec"] = round(time.monotonic() - start_mono, 1)
        report["final_diagnostics"] = final_diag
        report["final_proc_stats"] = final_pstat
        report["rss_delta_mb"] = rss_delta_mb
        report["fd_delta"] = fd_delta
        report["graceful_stop_sec"] = stop_s
        report["bridge_exit_code"] = rc
        report["u1_total_meters"] = u1.meter_rx_count
        report["u2_total_meters"] = u2.meter_rx_count
        report["passed"] = len(anomalies) == 0

        Path(args.report_path).write_text(json.dumps(report, indent=2, ensure_ascii=False))
        log(f"=== SOAK TEST COMPLETE | passed={report['passed']} | anomalies={len(anomalies)} | RSS delta={rss_delta_mb:+.2f}MB | FD delta={fd_delta:+d} ===")
        if anomalies:
            for a in anomalies:
                log(f"  ANOMALY: {a}")
        return 0 if report["passed"] else 1

    finally:
        stop_event.set()
        if bridge_proc is not None and bridge_proc.poll() is None:
            bridge_proc.terminate()
            try:
                bridge_proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                bridge_proc.kill()
                bridge_proc.wait()
        if bridge_log_file is not None and not bridge_log_file.closed:
            bridge_log_file.close()

        # P1-4 strict Pro Tools session cleanup
        cleanup_err: Optional[Exception] = None
        try:
            ptsl_ensure_stopped()
            if open_ptx is not None:
                with hs.PTSLClient("OpenDOFSoakClose", "OpenDOFSoakClose") as pt:
                    cur = Path(pt.get_session_info().get("session_path", "")).resolve()
                    if temp_root is None or temp_root.resolve() not in cur.parents:
                        raise RuntimeError(f"Refusing to close session outside temp root: {cur}")
                    pt.close_session(save_on_close=False)
                time.sleep(1.5)
                hs.assert_no_open_session(retries=15, delay=0.5)
        except Exception as exc:
            cleanup_err = exc

        if cleanup_err is None and temp_root is not None and temp_root.exists():
            shutil.rmtree(temp_root)
            log("P1-4 Cleanup OK: Pro Tools confirmed PT_NoOpenedSession & temp dir removed.")
        elif cleanup_err is not None:
            log(f"P1-4 Cleanup WARNING (temp dir preserved at {temp_root}): {cleanup_err}")

        if sha_before and hs.MCP_TEST_LAB_PTX.exists():
            assert hs.sha256_file(hs.MCP_TEST_LAB_PTX) == sha_before, "MCP_Test_Lab.ptx SHA-256 changed!"
        assert hs.protools_mcp_git_clean(), "protools-mcp git status dirty!"


if __name__ == "__main__":
    raise SystemExit(main())
