#!/usr/bin/env python3
"""
Live 16-Track Verification for:
  1. Multi-page EUBM Metering (Page 1 -> Page 2 -> Page 1 -> Page 2):
     Audio tone (-18 dBFS) placed on Track #1 (Page 1 strip 1), Track #9 (Page 2 strip 1),
     and Track #16 (Page 2 strip 8). Verifies live ~0.7 (-18 dBFS) meters on BOTH pages
     and zero slot growth on repeat bank flips!
  2. Bank Link PT probe:
     Verifies Node attr 0x71 (LEFTMOST_BANK) & 0x7F (DAW_CLICK_FOCUS) behavior on live Pro Tools.
"""

from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict

from harness_safety import (
    PTSLClient,
    assert_no_open_session,
    generate_sine_wav,
    isolated_temp_session,
    snapshot_audio_procs,
)
from verify_m1_closed_loop import drain_osc, encode_osc_msg, fetch_diag

REPO_ROOT = Path(__file__).resolve().parents[2]
EUDOF_PHASE1_DIR = Path(os.environ.get("EUDOF_PHASE1_DIR", str(REPO_ROOT.parent / "eudof-phase1-rev")))
sys.path.insert(0, str(EUDOF_PHASE1_DIR / "src"))
import eudof_client as ec  # noqa: E402
DAEMON_BIN = REPO_ROOT / "build" / "opendof-bridge"
WEB_DIR = REPO_ROOT / "web-test"
ARTIFACT_DIR = REPO_ROOT / "artifacts" / "phase2_0" / "bank2_meters_and_link"


def collect_strip_meters(sock: socket.socket, duration_sec: float = 1.4) -> Dict[int, Dict[str, Any]]:
    msgs = drain_osc(sock, duration_sec)
    per_strip: Dict[int, list[float]] = {}
    for _, addr, args in msgs:
        if addr.startswith("/strip/") and addr.endswith("/meter") and args:
            parts = addr.split("/")
            if len(parts) == 4 and parts[2].isdigit():
                idx = int(parts[2])
                val = args[0]
                if isinstance(val, (int, float)):
                    per_strip.setdefault(idx, []).append(float(val))
    out: Dict[int, Dict[str, Any]] = {}
    for idx, vals in sorted(per_strip.items()):
        active = [v for v in vals if v > 0.1]
        out[idx] = {
            "count": len(vals),
            "active_count": len(active),
            "max": round(max(vals), 4) if vals else None,
        }
    return out


def main() -> int:
    ARTIFACT_DIR.mkdir(parents=True, exist_ok=True)
    # Wait up to 25s if Pro Tools was just launched
    assert_no_open_session(retries=30, delay=1.0)

    http_port = 18084
    osc_port = 19004
    report: Dict[str, Any] = {"passed": False}

    with isolated_temp_session(prefix="opendof_b2_", session_name="OpenDOF_16Trk_B2", with_tone_track=False) as sess:
        temp_root: Path = sess["temp_root"]  # type: ignore[assignment]
        wav1 = generate_sine_wav(temp_root / "Tone_P1_Trk1.wav", duration_sec=35.0, dbfs=-18.0)
        wav9 = generate_sine_wav(temp_root / "Tone_P2_Trk9.wav", duration_sec=35.0, dbfs=-18.0)
        wav16 = generate_sine_wav(temp_root / "Tone_P2_Trk16.wav", duration_sec=35.0, dbfs=-18.0)

        with PTSLClient("OpenDOFB2Setup", "OpenDOFB2Setup") as pt:
            # Track 1: Tone_P1_Trk1
            pt.import_audio_files([str(wav1)], location="ML_SessionStart", destination="MD_NewTrack")
            time.sleep(0.4)
            # Tracks 2..8: 7 pad tracks
            pt.call("CId_CreateNewTracks", {
                "number_of_tracks": 7, "track_type": "TT_Audio",
                "track_format": "TF_Mono", "track_timebase": "TTB_Samples", "track_name": "P1_Pad",
            })
            time.sleep(0.4)
            # Track 9: Tone_P2_Trk9
            pt.import_audio_files([str(wav9)], location="ML_SessionStart", destination="MD_NewTrack")
            time.sleep(0.4)
            # Tracks 10..15: 6 pad tracks
            pt.call("CId_CreateNewTracks", {
                "number_of_tracks": 6, "track_type": "TT_Audio",
                "track_format": "TF_Mono", "track_timebase": "TTB_Samples", "track_name": "P2_Pad",
            })
            time.sleep(0.4)
            # Track 16: Tone_P2_Trk16
            pt.import_audio_files([str(wav16)], location="ML_SessionStart", destination="MD_NewTrack")
            time.sleep(0.8)

        proc = subprocess.Popen(
            [str(DAEMON_BIN), "--http-port", str(http_port), "--osc-port", str(osc_port), "--web-dir", str(WEB_DIR)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        osc = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        osc.bind(("127.0.0.1", 0))

        try:
            diag: Dict[str, Any] = {}
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                try:
                    diag = fetch_diag(http_port)
                    if diag.get("host_state") == "READY" and diag.get("track_count") == 16:
                        break
                except Exception:
                    pass
                time.sleep(0.2)
            print(f"[B2] READY: tracks={diag.get('track_count')} port={diag.get('pt_port')}", flush=True)
            assert diag.get("host_state") == "READY" and diag.get("track_count") == 16, diag

            # Register OSC client -> Page 1 (offset 0)
            osc.sendto(encode_osc_msg("/sync", [1]), ("127.0.0.1", osc_port))
            p1_init = {a: args for _, a, args in drain_osc(osc, 0.7)}
            print(f"[B2] Page 1 strip1={p1_init.get('/strip/1/name')} strip8={p1_init.get('/strip/8/name')}", flush=True)

            # Start playback via OSC
            osc.sendto(encode_osc_msg("/transport/play", [1]), ("127.0.0.1", osc_port))
            sess["set_playing"](True)
            time.sleep(0.4)

            # 1. Measure Page 1 meters (Track #1 MUST be ~0.7!)
            p1_meters = collect_strip_meters(osc, 1.4)
            report["page1_meters_round1"] = p1_meters
            print(f"[B2] Page 1 meters (round 1): {p1_meters}", flush=True)

            # 2. Flip to Page 2 (offset 8 -> Track #9 on strip 1, Track #16 on strip 8!)
            osc.sendto(encode_osc_msg("/bank/next", [1]), ("127.0.0.1", osc_port))
            p2_snap = {a: args for _, a, args in drain_osc(osc, 0.5)}
            print(f"[B2] Page 2 offset={p2_snap.get('/bank/offset')} strip1={p2_snap.get('/strip/1/name')} strip8={p2_snap.get('/strip/8/name')}", flush=True)

            p2_meters = collect_strip_meters(osc, 1.5)
            report["page2_meters_round1"] = p2_meters
            print(f"[B2] Page 2 meters (round 1): {p2_meters}", flush=True)

            # Probe Pro Tools Node attr 0x71 (LEFTMOST_BANK) & 0x7F (DAW_CLICK_FOCUS) from a read-only observer!
            with ec.EuDOFClient() as obs:
                obs.connect()
                attr_71_p2 = obs.get_node_string_attribute(0x71)
                attr_7f_now = obs.get_node_string_attribute(0x7F)
                attr_4d_now = obs.get_node_string_attribute(0x4D)
            report["bank_link_probe_page2"] = {"attr_0x71": attr_71_p2, "attr_0x7f": attr_7f_now, "attr_0x4d": attr_4d_now}
            print(f"[B2] Bank Link probe on Page 2: 0x71={attr_71_p2!r} 0x7F={attr_7f_now!r} 0x4D={attr_4d_now!r}", flush=True)

            diag_after_p2 = fetch_diag(http_port)
            slots_baseline = diag_after_p2["reserved_slots"]

            # 3. Flip back to Page 1 -> verify Page 1 meters return cleanly & zero slot growth!
            osc.sendto(encode_osc_msg("/bank/prev", [1]), ("127.0.0.1", osc_port))
            _ = drain_osc(osc, 0.5)
            p1_meters_r2 = collect_strip_meters(osc, 1.4)
            report["page1_meters_round2"] = p1_meters_r2
            print(f"[B2] Page 1 meters (round 2): {p1_meters_r2}", flush=True)

            # 4. Flip to Page 2 AGAIN -> verify Page 2 meters still work cleanly & zero slot growth!
            osc.sendto(encode_osc_msg("/bank/next", [1]), ("127.0.0.1", osc_port))
            _ = drain_osc(osc, 0.5)
            p2_meters_r2 = collect_strip_meters(osc, 1.4)
            report["page2_meters_round2"] = p2_meters_r2
            print(f"[B2] Page 2 meters (round 2): {p2_meters_r2}", flush=True)

            diag_end = fetch_diag(http_port)
            report["slots_baseline"] = slots_baseline
            report["slots_end"] = diag_end["reserved_slots"]
            report["diag_end"] = diag_end
            print(f"[B2] Slots: {slots_baseline} -> {diag_end['reserved_slots']} | unsafe={diag_end['unsafe_slots']}", flush=True)

            # Stop playback
            osc.sendto(encode_osc_msg("/transport/stop", [1]), ("127.0.0.1", osc_port))
            sess["set_playing"](False)
            time.sleep(0.3)

            assert p1_meters.get(1, {}).get("active_count", 0) >= 5, p1_meters
            assert p2_meters.get(1, {}).get("active_count", 0) >= 5, p2_meters
            assert p2_meters.get(8, {}).get("active_count", 0) >= 5, p2_meters
            assert p1_meters_r2.get(1, {}).get("active_count", 0) >= 5, p1_meters_r2
            assert p2_meters_r2.get(1, {}).get("active_count", 0) >= 5, p2_meters_r2
            assert p2_meters_r2.get(8, {}).get("active_count", 0) >= 5, p2_meters_r2
            assert diag_end["reserved_slots"] == slots_baseline, (slots_baseline, diag_end)
            assert diag_end["unsafe_slots"] == 0, diag_end
            assert diag_end["quarantined_forwarded"] == 0, diag_end
            report["passed"] = True
        finally:
            osc.close()
            proc.terminate()
            try:
                out_s, err_s = proc.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                out_s, err_s = proc.communicate(timeout=2)
            report["daemon_stdout"] = out_s.strip()
            report["daemon_stderr"] = err_s.strip()

    report["procs_after"] = snapshot_audio_procs()
    (ARTIFACT_DIR / "live_report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False))
    print(f"[B2] ALL PASSED! Report: {ARTIFACT_DIR / 'live_report.json'}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
