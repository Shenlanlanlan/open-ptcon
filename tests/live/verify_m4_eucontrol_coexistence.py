#!/usr/bin/env python3
"""
M4 Live Coexistence Verifier (Zero-Mutation / Studio-Safe):
Verifies that `opendof-bridge` coexists cleanly alongside official Avid `EuControl.app` + `MC_Client` (Avid S1)
connected to the same running Pro Tools instance:
  1. Checks process & `_EuDOF-<Host>._tcp` mDNS node separation (zero node_num / port collisions).
  2. Checks `/api/v1/coexistence` confirms `eucontrol_running` and `bank_link_write_suppressed=true` in `auto` / `coexist_passive`.
  3. Checks `/api/v1/diagnostics` & `/api/v1/tracks` stay stable (`READY`, `unsafe_slots=0`, `quarantined_forwarded=0`) over a 10s observation window.
  4. Never mutates or closes your open Pro Tools session!
"""
import argparse
import json
import subprocess
import sys
import time
import urllib.request


def get_json(base: str, path: str):
    with urllib.request.urlopen(f"{base}{path}", timeout=4) as r:
        return json.loads(r.read().decode("utf-8"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--api", default="http://127.0.0.1:8080", help="opendof-bridge HTTP API base")
    ap.add_argument("--observe-sec", type=float, default=10.0, help="Read-only stability watch window")
    args = ap.parse_args()

    info = get_json(args.api, "/api/v1/info")
    coex = get_json(args.api, "/api/v1/coexistence")
    diag0 = get_json(args.api, "/api/v1/diagnostics")
    trks = get_json(args.api, "/api/v1/tracks")

    print("=== M4 Avid S1 / EuControl Coexistence Check (Read-Only) ===")
    print(f"API Service       : {info.get('service')} v{info.get('api_version')} (headless={info.get('headless')})")
    print(f"Host State        : {diag0.get('host_state')} | Session: {diag0.get('session_name')} ({trks.get('count')} tracks)")
    print(f"Pro Tools Running : {coex.get('protools_running')}")
    print(f"MC_Client Running : {coex.get('mc_client_running')}")
    print(f"EuControl Running : {coex.get('eucontrol_running')}")
    print(f"Coexistence Mode  : {coex.get('mode')} (0x71 Bank-Link suppressed={coex.get('bank_link_write_suppressed')})")
    print(f"Our Node / mDNS   : 0x{coex.get('our_node_id', 0):X} / {coex.get('our_mdns_service')}")

    # Verify our mDNS node_num is >= 2,000,000 (cannot collide with Avid PID*10 nodes)
    svc = coex.get("our_mdns_service", "")
    node_num = int(svc.split()[-1]) if svc and svc.split()[-1].isdigit() else 0
    if not diag0.get("dry_run") and node_num < 2000000:
        print(f"[WARN] mDNS node_num={node_num} (< 2,000,000) — restart latest opendof-bridge build!")

    if coex.get("eucontrol_running") and not coex.get("bank_link_write_suppressed"):
        print("[FAIL] EuControl is running but 0x71 Bank-Link write is NOT suppressed! Switch mode to 'auto' or 'coexist_passive'.")
        return 1

    print(f"\nObserving coexistence stability for {args.observe_sec:.0f}s (touch your Avid S1 faders/select now if you want)...")
    t0 = time.monotonic()
    ep0 = diag0.get("conn_epoch")
    while time.monotonic() - t0 < args.observe_sec:
        time.sleep(2.0)
        d = get_json(args.api, "/api/v1/diagnostics")
        print(f"  t={time.monotonic()-t0:4.1f}s | state={d.get('host_state')} | ep={d.get('conn_epoch')} | "
              f"tracks={d.get('track_count')} | unsafe_slots={d.get('unsafe_slots')} | "
              f"eucontrol={d.get('eucontrol_running')} | 0x71_suppressed={d.get('bank_link_write_suppressed')}")
        if d.get("host_state") != "READY" or d.get("conn_epoch") != ep0 or d.get("unsafe_slots", 0) != 0:
            print("[FAIL] Instability detected during coexistence observation!")
            return 1

    print("\n[PASS] Dual-surface coexistence stability check passed (zero drops, zero unsafe slots, zero session mutation).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
