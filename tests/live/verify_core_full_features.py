#!/usr/bin/env python3
"""
Live verification of full C++20 opendof-bridge EUCON core features on an isolated temp Pro Tools session:
  1. Automation Mode read & switch (Read -> Touch -> Read)
  2. AAX Plugin catalog, headless mount (Dyn3 Compressor), parameter readback (TSIL),
     parameter delta nudge + TSIL verify, bypass toggle (prim=8 readback), window toggle (Attr 80), unmount
  3. Sends & I/O options enumeration, Send A bus assignment (no timeout / no blind retry), Send A level nudge
  4. Full 1,211 Global Command Tree enumeration & live execution (Play / Stop verified by PTSL)
  5. Pan live move via OSC + TSIL readback
  6. Slot hygiene & zero-reconnect invariant check
"""

from __future__ import annotations

import json
import os
import socket
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tests" / "live"))
from harness_safety import isolated_temp_session  # noqa: E402

MCP_DIR = Path(os.environ.get("PROTOOLS_MCP_DIR", str(REPO_ROOT.parent / "protools-mcp")))
sys.path.insert(0, str(MCP_DIR / "src"))
from protools_mcp.ptsl_client import PTSLClient  # noqa: E402


def http_get_json(port: int, path: str, timeout: float = 20.0) -> dict:
    url = f"http://127.0.0.1:{port}{path}"
    with urllib.request.urlopen(url, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def pack_osc_str(s: str) -> bytes:
    b = s.encode("utf-8") + b"\x00"
    while len(b) % 4 != 0:
        b += b"\x00"
    return b


def encode_osc(addr: str, *args) -> bytes:
    tags = ","
    body = bytearray()
    for a in args:
        if isinstance(a, float):
            tags += "f"
            body += struct.pack("!f", a)
        elif isinstance(a, int):
            tags += "i"
            body += struct.pack("!i", a)
        elif isinstance(a, str):
            tags += "s"
            body += pack_osc_str(a)
    return pack_osc_str(addr) + pack_osc_str(tags) + bytes(body)


def main() -> int:
    bin_path = REPO_ROOT / "build" / "opendof-bridge"
    if not bin_path.exists():
        raise FileNotFoundError(f"Missing binary: {bin_path}")

    out_dir = REPO_ROOT / "artifacts" / "phase2_0" / "core_full_features"
    out_dir.mkdir(parents=True, exist_ok=True)

    osc_port = 19100
    web_port = 18100
    report: dict = {"ok": False, "checks": {}}

    with isolated_temp_session(
        prefix="opendof_full_",
        session_name="OpenDOF_FullCore_Temp",
        with_tone_track=True,
    ) as ctx:
        proc = subprocess.Popen(
            [
                str(bin_path),
                "--osc-port", str(osc_port),
                "--http-port", str(web_port),
                "--web-dir", str(REPO_ROOT / "web-test"),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            # Wait for Ready
            diag = {}
            deadline = time.monotonic() + 20.0
            while time.monotonic() < deadline:
                try:
                    diag = http_get_json(web_port, "/api/diagnostics", timeout=2.0)
                    if diag.get("host_state") == "READY" and diag.get("track_count", 0) >= 1:
                        break
                except Exception:
                    pass
                time.sleep(0.25)
            assert diag.get("host_state") == "READY", f"Daemon not READY: {diag}"
            report["initial_diagnostics"] = diag

            # 1. Automation Mode (Read -> Touch -> Read)
            am0 = http_get_json(web_port, "/api/track/0/auto_mode")
            am_touch = http_get_json(web_port, "/api/track/0/auto_mode?set=Touch")
            am_read = http_get_json(web_port, "/api/track/0/auto_mode?set=Read")
            report["checks"]["automation_mode"] = {
                "initial": am0,
                "set_touch": am_touch,
                "set_read": am_read,
            }
            assert am0.get("ok") and am0.get("mode"), f"Auto mode read failed: {am0}"
            assert am_touch.get("ok") and am_touch.get("readback_label", "").lower() == "touch", f"Set Touch failed: {am_touch}"
            assert am_read.get("ok") and am_read.get("readback_label", "").lower() == "read", f"Set Read failed: {am_read}"

            # 2. AAX Plugin Lifecycle (Catalog -> Mount -> List -> Params -> Nudge -> Bypass -> Window -> Unmount)
            cat = http_get_json(web_port, "/api/track/0/plugin/a/catalog?cat=Dynamics", timeout=25.0)
            assert len(cat.get("categories", [])) >= 5, f"Too few plugin categories: {cat}"
            dyn_plugs = cat.get("plugins", [])
            assert len(dyn_plugs) >= 1, f"No Dynamics plugins found: {cat}"
            target_plug = next((p for p in dyn_plugs if "dyn3" in p.lower() and "comp" in p.lower()), dyn_plugs[0])

            mnt = http_get_json(
                web_port,
                f"/api/track/0/plugin/a/mount?name={urllib.parse.quote(target_plug)}&cat=Dynamics",
                timeout=25.0,
            )
            assert mnt.get("ok"), f"Mount failed: {mnt}"
            time.sleep(0.5)

            plugs_after_mount = http_get_json(web_port, "/api/track/0/plugins")
            assert plugs_after_mount.get("count", 0) >= 1, f"Mounted plugin not listed: {plugs_after_mount}"

            params = http_get_json(web_port, "/api/track/0/plugin/a/params", timeout=20.0)
            assert params.get("count", 0) >= 5, f"Too few plugin params: {params}"
            # Pick Threshold (mid-range) or Gain (0..+40 dB -> nudge +10!)
            nudge_item = next(
                (p for p in params["params"] if "thresh" in p["name"].lower()),
                next(
                    (p for p in params["params"] if any(k in p["name"].lower() for k in ("gain", "ratio", "attack", "release"))),
                    params["params"][0],
                ),
            )
            nudge_target = nudge_item["name"]
            nudge_delta = 10 if ("gain" in nudge_target.lower() or nudge_item.get("display", "").startswith("0.0")) else -8
            nudge = http_get_json(
                web_port,
                f"/api/track/0/plugin/a/param?name={urllib.parse.quote(nudge_target)}&delta={nudge_delta}",
                timeout=15.0,
            )
            assert nudge.get("ok") and nudge.get("after") and nudge.get("after") != nudge.get("before"), f"Param nudge failed: {nudge}"

            byp1 = http_get_json(web_port, "/api/track/0/plugin/a/bypass")
            time.sleep(0.25)
            byp2 = http_get_json(web_port, "/api/track/0/plugin/a/bypass")
            assert byp1.get("ok") and byp1.get("bypassed_protocol") is True, f"Bypass ON failed: {byp1}"
            assert byp2.get("ok") and byp2.get("bypassed_protocol") is False, f"Bypass OFF failed: byp1={byp1} byp2={byp2}"

            win_open = http_get_json(web_port, "/api/track/0/plugin/a/window?open=1")
            win_close = http_get_json(web_port, "/api/track/0/plugin/a/window?open=0")
            assert win_open.get("ok") and win_close.get("ok"), f"Plugin window failed: {win_open}, {win_close}"

            unmnt = http_get_json(web_port, "/api/track/0/plugin/a/mount?name=none", timeout=15.0)
            time.sleep(0.4)
            plugs_after_unmount = http_get_json(web_port, "/api/track/0/plugins")
            assert unmnt.get("ok") and plugs_after_unmount.get("count", -1) == 0, f"Unmount failed: {unmnt}, {plugs_after_unmount}"

            report["checks"]["aax_plugins"] = {
                "categories_count": len(cat["categories"]),
                "dynamics_plugins_count": len(dyn_plugs),
                "mounted": mnt,
                "listed_after_mount": plugs_after_mount,
                "params_count": params["count"],
                "sample_params": params["params"][:6],
                "nudge": nudge,
                "bypass_on": byp1,
                "bypass_off": byp2,
                "window_open": win_open,
                "window_close": win_close,
                "unmounted": unmnt,
                "listed_after_unmount": plugs_after_unmount,
            }

            # 3. Sends & I/O Routing
            io_opts = http_get_json(web_port, "/api/track/0/io_options?target=send&slot=0")
            assert len(io_opts.get("buses", [])) >= 1, f"No Send buses enumerated: {io_opts}"

            t_route0 = time.monotonic()
            route_res = http_get_json(web_port, "/api/track/0/route?target=send&cat=bus&delta=1&slot=0", timeout=15.0)
            route_ms = round((time.monotonic() - t_route0) * 1000.0, 1)
            sends_after = http_get_json(web_port, "/api/track/0/sends")
            assert route_res.get("ok") and sends_after.get("count", 0) >= 1, f"Send assign failed: {route_res}, {sends_after}"

            send_lvl = http_get_json(web_port, "/api/track/0/send/a/level?delta=15")
            assert send_lvl.get("ok"), f"Send level nudge failed: {send_lvl}"

            report["checks"]["sends_and_io"] = {
                "physical_count": len(io_opts.get("physical", [])),
                "buses_count": len(io_opts.get("buses", [])),
                "sample_buses": io_opts.get("buses", [])[:6],
                "route_elapsed_ms": route_ms,
                "route_result": route_res,
                "sends_after": sends_after,
                "send_level_nudge": send_lvl,
            }

            # 4. Full 1,211 Global Command Tree & Live Execution
            t_cmd0 = time.monotonic()
            cmds = http_get_json(web_port, "/api/commands", timeout=30.0)
            cmd_enum_ms = round((time.monotonic() - t_cmd0) * 1000.0, 1)
            assert cmds.get("total", 0) >= 1000, f"Expected 1000+ global commands, got {cmds}"

            exec_play = http_get_json(web_port, "/api/exec?q=" + urllib.parse.quote("Transport/Playback/Play"))
            ctx["set_playing"](True)
            time.sleep(0.4)
            with PTSLClient("OpenDOFVerify", "OpenDOFVerify") as pt:
                st_play = pt.call("CId_GetTransportState", {})
            exec_stop = http_get_json(web_port, "/api/exec?q=" + urllib.parse.quote("Transport/Playback/Stop"))
            time.sleep(0.4)
            with PTSLClient("OpenDOFVerify", "OpenDOFVerify") as pt:
                st_stop = pt.call("CId_GetTransportState", {})
            ctx["set_playing"](False)

            assert exec_play.get("ok") and st_play.get("current_setting") == "TState_TransportPlaying", f"Play failed: {exec_play}, {st_play}"
            assert exec_stop.get("ok") and st_stop.get("current_setting") != "TState_TransportPlaying", f"Stop failed: {exec_stop}, {st_stop}"

            report["checks"]["global_commands"] = {
                "total_commands": cmds["total"],
                "enum_ms": cmd_enum_ms,
                "exec_play": exec_play,
                "ptsl_after_play": st_play.get("current_setting"),
                "exec_stop": exec_stop,
                "ptsl_after_stop": st_stop.get("current_setting"),
            }

            # 5. Pan Live Move via OSC + TSIL Readback
            pan_before = http_get_json(web_port, "/api/track/0/pan")
            osc_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                osc_sock.sendto(encode_osc("/sync", 1), ("127.0.0.1", osc_port))
                time.sleep(0.2)
                osc_sock.sendto(encode_osc("/strip/1/pan", -0.65), ("127.0.0.1", osc_port))
                time.sleep(0.35)
                pan_left = http_get_json(web_port, "/api/track/0/pan")
                osc_sock.sendto(encode_osc("/strip/1/pan", 0.0), ("127.0.0.1", osc_port))
                time.sleep(0.35)
                pan_center = http_get_json(web_port, "/api/track/0/pan")
            finally:
                osc_sock.close()

            val_before = (pan_before["params"][0]["display"], pan_before["params"][0]["raw_int"]) if pan_before.get("params") else ("", -1)
            val_left = (pan_left["params"][0]["display"], pan_left["params"][0]["raw_int"]) if pan_left.get("params") else ("", -1)
            val_center = (pan_center["params"][0]["display"], pan_center["params"][0]["raw_int"]) if pan_center.get("params") else ("", -1)
            assert pan_before.get("count", 0) >= 1 and val_left != val_center and val_left[1] == 35 and val_center[1] == 100, (
                f"Pan did not move as expected: before={pan_before}, left={pan_left}, center={pan_center}"
            )
            report["checks"]["pan_live"] = {
                "before": pan_before["params"][:2],
                "after_left": pan_left["params"][:2],
                "after_center": pan_center["params"][:2],
            }

            # 6. Final Diagnostics & Zero-Reconnect / Zero-Unsafe-Slot Invariant
            final_diag = http_get_json(web_port, "/api/diagnostics")
            report["final_diagnostics"] = final_diag
            assert final_diag.get("conn_epoch") == 1, f"Unexpected reconnect during test: {final_diag}"
            assert final_diag.get("unsafe_slots") == 0, f"Unsafe slots leaked: {final_diag}"
            assert final_diag.get("quarantined_forwarded") == 0, f"Quarantined forwarded: {final_diag}"

            report["ok"] = True
        finally:
            proc.terminate()
            try:
                out, err = proc.communicate(timeout=4.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                out, err = proc.communicate()
            report["daemon_stderr_tail"] = err[-1200:] if err else ""

    report_path = out_dir / "live_report.json"
    report_path.write_text(json.dumps(report, indent=2, ensure_ascii=False))
    print(json.dumps(report, indent=2, ensure_ascii=False))
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
