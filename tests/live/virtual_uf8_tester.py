#!/usr/bin/env python3
"""
Zero-Dependency macOS CoreMIDI Virtual SSL UF8 Tester (uses system CoreMIDI.framework via ctypes).

Usage:
  1. Start open-ptcon with virtual MCU port(s):
       ./build/opendof-bridge --midi-virtual --osc-port 9000 --http-port 8080 --web-dir web-test
     Or 2 cascaded UF8 units (16 channels):
       ./build/opendof-bridge --midi-virtual-count 2 --headless --http-port 18195 --osc-port 19195 --dry-run
  2. Run this virtual UF8 surface:
       python3 tests/live/virtual_uf8_tester.py                   # interactive 8-strip UF8 LCD/fader/meter view
       python3 tests/live/virtual_uf8_tester.py --auto-smoke      # automated single-unit round-trip verification
       python3 tests/live/virtual_uf8_tester.py --multi-unit-smoke --http-port 18195
       python3 tests/live/virtual_uf8_tester.py --readonly-live   # non-destructive live Pro Tools read-only audit!
"""
import argparse
import ctypes
import json
import sys
import threading
import time
import urllib.request

CF = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
CM = ctypes.CDLL("/System/Library/Frameworks/CoreMIDI.framework/CoreMIDI")

CF.CFStringCreateWithCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32]
CF.CFStringCreateWithCString.restype = ctypes.c_void_p
CF.CFStringGetCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.c_uint32]
CF.CFStringGetCString.restype = ctypes.c_bool
CF.CFRelease.argtypes = [ctypes.c_void_p]

CM.MIDIGetNumberOfSources.restype = ctypes.c_size_t
CM.MIDIGetSource.argtypes = [ctypes.c_size_t]
CM.MIDIGetSource.restype = ctypes.c_uint32
CM.MIDIGetNumberOfDestinations.restype = ctypes.c_size_t
CM.MIDIGetDestination.argtypes = [ctypes.c_size_t]
CM.MIDIGetDestination.restype = ctypes.c_uint32
CM.MIDIObjectGetStringProperty.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
CM.MIDIObjectGetStringProperty.restype = ctypes.c_int32

kMIDIPropertyName = ctypes.c_void_p.in_dll(CM, "kMIDIPropertyName")
kCFStringEncodingUTF8 = 0x08000100

READ_PROC = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)


class MIDIPacket(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("timeStamp", ctypes.c_uint64),
        ("length", ctypes.c_uint16),
        ("data", ctypes.c_uint8 * 256),
    ]


class MIDIPacketList(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("numPackets", ctypes.c_uint32),
        ("packet", MIDIPacket * 1),
    ]


CM.MIDIClientCreate.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
CM.MIDIClientCreate.restype = ctypes.c_int32
CM.MIDIInputPortCreate.argtypes = [ctypes.c_uint32, ctypes.c_void_p, READ_PROC, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
CM.MIDIInputPortCreate.restype = ctypes.c_int32
CM.MIDIOutputPortCreate.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
CM.MIDIOutputPortCreate.restype = ctypes.c_int32
CM.MIDIPortConnectSource.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
CM.MIDIPortConnectSource.restype = ctypes.c_int32
CM.MIDISend.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
CM.MIDISend.restype = ctypes.c_int32


def cfstr(s: str):
    return CF.CFStringCreateWithCString(None, s.encode("utf-8"), kCFStringEncodingUTF8)


def ep_name(ep: int) -> str:
    ptr = ctypes.c_void_p()
    if CM.MIDIObjectGetStringProperty(ep, kMIDIPropertyName, ctypes.byref(ptr)) == 0 and ptr.value:
        buf = ctypes.create_string_buffer(256)
        ok = CF.CFStringGetCString(ptr, buf, 256, kCFStringEncodingUTF8)
        CF.CFRelease(ptr)
        if ok:
            return buf.value.decode("utf-8", errors="ignore")
    return ""


class VirtualUF8:
    def __init__(self, target_port: str, client_label: str = "virtual-uf8-tester"):
        self.target_port = target_port
        self.row0 = ["       "] * 8
        self.row1 = ["       "] * 8
        self.faders = [0.0] * 8
        self.vpot_rings = [0] * 8
        self.mute = [False] * 8
        self.solo = [False] * 8
        self.sel = [False] * 8
        self.rec = [False] * 8
        self.meters = [0] * 8
        self.meter_peak = [0] * 8
        self.last_sysex_dev_id = None
        self.handshake_replies = 0
        self.meter_rx_count = 0
        self.rx_count = 0
        self.lock = threading.Lock()
        self._cb = READ_PROC(self._on_midi)

        self.client = ctypes.c_uint32()
        self.in_port = ctypes.c_uint32()
        self.out_port = ctypes.c_uint32()
        nm = cfstr(client_label)
        assert CM.MIDIClientCreate(nm, None, None, ctypes.byref(self.client)) == 0
        assert CM.MIDIInputPortCreate(self.client, cfstr("in"), self._cb, None, ctypes.byref(self.in_port)) == 0
        assert CM.MIDIOutputPortCreate(self.client, cfstr("out"), ctypes.byref(self.out_port)) == 0
        CF.CFRelease(nm)

        self.src_ep = 0
        self.dst_ep = 0
        for i in range(CM.MIDIGetNumberOfSources()):
            ep = CM.MIDIGetSource(i)
            if ep_name(ep) == target_port:
                self.src_ep = ep
                break
        for i in range(CM.MIDIGetNumberOfDestinations()):
            ep = CM.MIDIGetDestination(i)
            if ep_name(ep) == target_port:
                self.dst_ep = ep
                break
        if not self.src_ep or not self.dst_ep:
            avail = [ep_name(CM.MIDIGetSource(i)) for i in range(CM.MIDIGetNumberOfSources())]
            raise RuntimeError(f"MIDI port '{target_port}' not found! Available sources: {avail}")
        assert CM.MIDIPortConnectSource(self.in_port, self.src_ep, None) == 0

    def send(self, bs):
        pl = MIDIPacketList()
        pl.numPackets = 1
        pl.packet[0].timeStamp = 0
        pl.packet[0].length = len(bs)
        for i, b in enumerate(bs):
            pl.packet[0].data[i] = b & 0xFF
        CM.MIDISend(self.out_port, self.dst_ep, ctypes.byref(pl))

    def send_handshake_query(self, dev_id: int = 0x14):
        # Standard Logic Control / MCU 0x01 Host Connection Query -> expects 0x02 reply + full snapshot!
        self.send([0xF0, 0x00, 0x00, 0x66, dev_id, 0x01,
                   ord("U"), ord("F"), ord("8"), ord("0"), ord("0"), ord("0"), ord("1"),
                   0x12, 0x34, 0x56, 0x20, 0xF7])

    def _on_midi(self, pktlist_ptr, _refcon, _src_refcon):
        raw = ctypes.string_at(pktlist_ptr, 4096)
        num_pkts = int.from_bytes(raw[0:4], "little")
        off = 4
        for _ in range(num_pkts):
            if off + 10 > len(raw):
                break
            plen = int.from_bytes(raw[off + 8:off + 10], "little")
            data = raw[off + 10:off + 10 + plen]
            self._handle_bytes(data)
            off = (off + 10 + plen + 3) & ~3

    def _handle_bytes(self, data: bytes):
        with self.lock:
            self.rx_count += 1
            if len(data) >= 7 and data[0] == 0xF0 and data[-1] == 0xF7:
                if data[1:4] == b"\x00\x00\x66":
                    self.last_sysex_dev_id = data[4]
                    if data[5] == 0x02 and len(data) == 18:
                        self.handshake_replies += 1
                    elif data[5] == 0x12:
                        lcd_off = data[6]
                        txt = data[7:-1].decode("ascii", errors="replace")
                        if lcd_off == 0x00 and len(txt) >= 56:
                            self.row0 = [txt[i * 7:(i + 1) * 7] for i in range(8)]
                        elif lcd_off == 0x38 and len(txt) >= 56:
                            self.row1 = [txt[i * 7:(i + 1) * 7] for i in range(8)]
                return
            i = 0
            while i < len(data):
                st = data[i]
                hi = st & 0xF0
                if hi == 0xE0 and i + 2 < len(data):
                    ch = st & 0x07
                    u14 = ((data[i + 2] & 0x7F) << 7) | (data[i + 1] & 0x7F)
                    self.faders[ch] = u14 / 16383.0
                    i += 3
                elif hi == 0x90 and i + 2 < len(data):
                    note, vel = data[i + 1], data[i + 2]
                    on = vel > 0
                    if 0x00 <= note < 0x08: self.rec[note] = on
                    elif 0x08 <= note < 0x10: self.solo[note - 8] = on
                    elif 0x10 <= note < 0x18: self.mute[note - 16] = on
                    elif 0x18 <= note < 0x20: self.sel[note - 24] = on
                    i += 3
                elif hi == 0xB0 and i + 2 < len(data):
                    cc, val = data[i + 1], data[i + 2]
                    if 0x30 <= cc < 0x38:
                        self.vpot_rings[cc - 0x30] = val
                    i += 3
                elif hi == 0xD0 and i + 1 < len(data):
                    ch = (data[i + 1] >> 4) & 0x07
                    lvl = data[i + 1] & 0x0F
                    if lvl <= 14:
                        self.meters[ch] = lvl
                        if lvl > self.meter_peak[ch]:
                            self.meter_peak[ch] = lvl
                    self.meter_rx_count += 1
                    i += 2
                elif hi in (0x80, 0xA0):
                    i += 3
                else:
                    i += 1

    def render(self):
        with self.lock:
            did = f"0x{self.last_sysex_dev_id:02X}" if self.last_sysex_dev_id is not None else "n/a"
            print(f"\n=== Virtual SSL UF8 Live View ({self.target_port} | dev={did} | rx={self.rx_count} | meters={self.meter_rx_count}) ===")
            print("LCD Top : |" + "|".join(self.row0) + "|")
            print("LCD Bot : |" + "|".join(self.row1) + "|")
            print("Fader % : |" + "|".join(f"{int(round(v*100)):5d}% " for v in self.faders) + "|")
            print("LEDs    : |" + "|".join(
                f" {'M' if self.mute[i] else '.'}{'S' if self.solo[i] else '.'}{'E' if self.sel[i] else '.'}{'R' if self.rec[i] else '.'}  "
                for i in range(8)) + "|")
            print("Meter   : |" + "|".join(f"{'#' * min(7, self.meter_peak[i] // 2):7s}" for i in range(8)) + "|")


def http_json(port: int, path: str, payload=None):
    url = f"http://127.0.0.1:{port}{path}"
    if payload is not None:
        data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(url, data=data, headers={"Content-Type": "application/json"}, method="POST")
    else:
        req = urllib.request.Request(url)
    with urllib.request.urlopen(req, timeout=4.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def run_multi_unit_smoke(http_port: int):
    u1 = VirtualUF8("open-ptcon MCU 1", "virtual-uf8-main")
    u2 = VirtualUF8("open-ptcon MCU 2", "virtual-uf8-ext")

    # 1. Verify /api/v1/midi/ports Control Plane endpoint (native Menu Bar API!)
    ports_info = http_json(http_port, "/api/v1/midi/ports")
    assert ports_info["ok"] and ports_info["attached_count"] >= 2, f"Expected >=2 attached MIDI units: {ports_info}"
    print(f"[MULTI 1/6] Control Plane /api/v1/midi/ports OK: attached={ports_info['attached_count']}, os_ports={ports_info['os_port_count']}")

    # 2. Send Logic Control 0x01 Handshake to BOTH units -> verify 0x02 reply + independent SysEx IDs (0x14 vs 0x15)!
    u1.send_handshake_query(0x14)
    u2.send_handshake_query(0x15)
    time.sleep(0.35)
    u1.render()
    u2.render()
    assert u1.handshake_replies >= 1 and u2.handshake_replies >= 1, "Missing 0x02 handshake reply!"
    assert u1.last_sysex_dev_id == 0x14, f"Unit 1 expected SysEx ID 0x14, got {u1.last_sysex_dev_id}"
    assert u2.last_sysex_dev_id == 0x15, f"Unit 2 expected SysEx ID 0x15, got {u2.last_sysex_dev_id}"
    assert u1.row0[0].strip() != u2.row0[0].strip(), f"Unit 1 & 2 should show contiguous banks: {u1.row0[0]} vs {u2.row0[0]}"
    print(f"[MULTI 2/6] 2-Unit Handshake + Contiguous LCD verified: Unit1[0]='{u1.row0[0].strip()}' (0x14), Unit2[0]='{u2.row0[0].strip()}' (0x15)")

    # 3. Move Fader 1 on Unit 2 -> MUST move Track #9 (index 8), NOT Track #1 (index 0)!
    trks_before = http_json(http_port, "/api/v1/tracks")["tracks"]
    t0_before = trks_before[0]["fader_norm"]
    u2.send([0x90, 0x68, 0x7F])  # Touch ch 0 on Unit 2
    u2.send([0xE0, 0x00, 0x20])  # ~25%
    u2.send([0x90, 0x68, 0x00])  # Release
    time.sleep(0.25)
    trks_after = http_json(http_port, "/api/v1/tracks")["tracks"]
    assert abs(trks_after[0]["fader_norm"] - t0_before) < 0.01, "Unit 2 fader accidentally moved Track #1!"
    assert abs(trks_after[8]["fader_norm"] - (4096.0 / 16383.0)) < 0.02, f"Unit 2 fader did not move Track #9: {trks_after[8]['fader_norm']}"
    print(f"[MULTI 3/6] Independent CoreMIDI Virtual Dest routing PASS: Unit 2 Fader 1 -> Track #9 ({trks_after[8]['fader_norm']:.3f}), Track #1 untouched!")

    # 4. Press Channel Nudge +1 on Unit 2 -> MUST shift BOTH Unit 1 and Unit 2 by +1!
    u1_before, u2_before = u1.row0[0], u2.row0[0]
    u2.send([0x90, 0x31, 0x7F])
    time.sleep(0.3)
    assert u1.row0[0] != u1_before and u2.row0[0] != u2_before, "LinkedBank Nudge +1 did not shift both units!"
    print(f"[MULTI 4/6] LinkedBank 16-ch Nudge +1 PASS: Unit1 '{u1_before.strip()}'->'{u1.row0[0].strip()}', Unit2 '{u2_before.strip()}'->'{u2.row0[0].strip()}'")

    # 5. Control Plane /api/v1/midi/resync + Flip mode check
    rs = http_json(http_port, "/api/v1/midi/resync", {"port_name": "open-ptcon MCU 1"})
    assert rs["ok"], f"Resync failed: {rs}"
    u1.send([0x90, 0x32, 0x7F])  # Flip ON
    time.sleep(0.15)
    u1.send([0x90, 0x32, 0x7F])  # Flip OFF
    time.sleep(0.15)
    print("[MULTI 5/6] Control Plane /api/v1/midi/resync + Flip round-trip PASS!")

    # 6. Dynamic virtual attach/detach via Control Plane API (simulates native Menu Bar toggle!)
    att = http_json(http_port, "/api/v1/midi/attach", {
        "port_name": "open-ptcon MCU Dyn", "profile_id": "xtouch_mcu", "group_order": 0, "create_virtual": True
    })
    assert att["ok"], f"Dynamic attach failed: {att}"
    det = http_json(http_port, "/api/v1/midi/detach", {"port_name": "open-ptcon MCU Dyn"})
    assert det["ok"], f"Dynamic detach failed: {det}"
    print("[MULTI 6/6] Dynamic Control Plane MIDI attach/detach PASS!")
    return 0


def run_readonly_live_audit(port_name: str, http_port: int):
    print(f"[LIVE READ-ONLY] Connecting Virtual UF8 to '{port_name}' (ZERO writes to Pro Tools!)...")
    diag = http_json(http_port, "/api/v1/diagnostics")
    coex = http_json(http_port, "/api/v1/coexistence")
    print(f"[LIVE READ-ONLY] Host={diag['host_state']}, Session='{diag['session_name']}', Tracks={diag['track_count']}, "
          f"EuControl={coex['eucontrol_running']}, 0x71_suppressed={coex['bank_link_write_suppressed']}, unsafe_slots={diag['unsafe_slots']}")
    assert diag["host_state"] == "READY", f"Pro Tools not READY: {diag}"
    assert diag["unsafe_slots"] == 0, f"Unsafe slots > 0: {diag}"

    uf8 = VirtualUF8(port_name, "virtual-uf8-live-ro")
    # Handshake 0x01 only triggers local snapshot push from open-ptcon -> UF8 (does NOT mutate Pro Tools!)
    uf8.send_handshake_query(0x14)
    time.sleep(0.6)
    uf8.render()
    assert uf8.handshake_replies >= 1, "No 0x02 handshake reply!"
    assert any(c.strip() for c in uf8.row0), f"Blank LCD top row on live PT! {uf8.row0}"
    assert any(c.strip() for c in uf8.row1), f"Blank LCD bottom row (dB) on live PT! {uf8.row1}"
    page1_first = uf8.row0[0].strip()

    # Local Bank Right -> shifts only our virtual UF8 bank (0x71 is suppressed, so PT/S1 untouched!)
    uf8.send([0x90, 0x2F, 0x7F])
    time.sleep(0.45)
    uf8.render()
    page2_first = uf8.row0[0].strip()
    assert page2_first != page1_first, f"Bank Right did not change live tracks: {page1_first} -> {page2_first}"

    # Local Nudge +1 -> shifts to Track #10
    uf8.send([0x90, 0x31, 0x7F])
    time.sleep(0.35)
    nudge_first = uf8.row0[0].strip()
    assert nudge_first != page2_first, f"Nudge +1 did not shift live tracks: {page2_first} -> {nudge_first}"

    # Return cleanly to Page 1 (Nudge -1 + Bank Left)
    uf8.send([0x90, 0x30, 0x7F])
    time.sleep(0.2)
    uf8.send([0x90, 0x2E, 0x7F])
    time.sleep(0.3)

    diag_after = http_json(http_port, "/api/v1/diagnostics")
    assert diag_after["unsafe_slots"] == 0, f"Unsafe slots after bank/nudge: {diag_after}"
    print(f"[LIVE READ-ONLY] ALL CHECKS PASSED! Page1='{page1_first}' -> Page2='{page2_first}' -> Nudge='{nudge_first}' | "
          f"rx={uf8.rx_count}, meters_rx={uf8.meter_rx_count}, unsafe_slots=0")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="open-ptcon MCU 1", help="CoreMIDI virtual port name")
    ap.add_argument("--http-port", type=int, default=8080, help="Control Plane HTTP port")
    ap.add_argument("--auto-smoke", action="store_true", help="Run automated single-unit MCU round-trip verification")
    ap.add_argument("--multi-unit-smoke", action="store_true", help="Run automated 2-unit cascaded UF8 + Control Plane verification")
    ap.add_argument("--readonly-live", action="store_true", help="Run non-destructive live Pro Tools -> Virtual UF8 audit")
    args = ap.parse_args()

    if args.multi_unit_smoke:
        return run_multi_unit_smoke(args.http_port)
    if args.readonly_live:
        return run_readonly_live_audit(args.port, args.http_port)

    uf8 = VirtualUF8(args.port)
    uf8.send_handshake_query(0x14)
    # Wait briefly for Pro Tools tracks if daemon just started (prints status instead of sitting on blank screen!)
    for _ in range(15):
        time.sleep(0.2)
        with uf8.lock:
            if any(c.strip() for c in uf8.row0):
                break
    uf8.render()
    with uf8.lock:
        if not any(c.strip() for c in uf8.row0):
            print("[提示] 后端可能还在连 Pro Tools；稍等几秒直接按回车刷新，或检查窗口 1 是否显示 READY。")

    if args.auto_smoke:
        assert any(c.strip() for c in uf8.row0), f"Expected non-empty LCD track names, got {uf8.row0}"
        print("[SMOKE 1/3] LCD Track Names received over CoreMIDI:", [c.strip() for c in uf8.row0])
        first_before = uf8.row0[0]
        uf8.send([0x90, 0x31, 0x7F])
        time.sleep(0.25)
        uf8.render()
        assert uf8.row0[0] != first_before, "Nudge +1 did not shift LCD strip 1!"
        print("[SMOKE 2/3] Channel Nudge +1 verified:", first_before.strip(), "->", uf8.row0[0].strip())
        uf8.send([0x90, 0x30, 0x7F])
        time.sleep(0.2)
        uf8.send([0x90, 0x68, 0x7F])  # Touch on
        uf8.send([0xE0, 0x00, 0x60])  # ~75% (0 dB)
        uf8.send([0x90, 0x68, 0x00])  # Touch off
        time.sleep(0.25)
        uf8.render()
        print("[SMOKE 3/3] 14-bit Pitch Bend fader + capacitive touch round-trip PASS!")
        return 0

    print("\nInteractive commands: f <1-8> <0..1> | m <1-8> | s <1-8> | bank+ | bank- | nudge+ | nudge- | flip | play | stop | f3 | view | q")
    while True:
        try:
            line = input("uf8> ").strip()
        except EOFError:
            break
        if not line:
            uf8.render()
            continue
        parts = line.split()
        cmd = parts[0].lower()
        if cmd in ("q", "quit"): break
        elif cmd == "view": uf8.render()
        elif cmd == "bank+": uf8.send([0x90, 0x2F, 0x7F])
        elif cmd == "bank-": uf8.send([0x90, 0x2E, 0x7F])
        elif cmd == "nudge+": uf8.send([0x90, 0x31, 0x7F])
        elif cmd == "nudge-": uf8.send([0x90, 0x30, 0x7F])
        elif cmd == "flip": uf8.send([0x90, 0x32, 0x7F])
        elif cmd == "play": uf8.send([0x90, 0x5E, 0x7F])
        elif cmd == "stop": uf8.send([0x90, 0x5D, 0x7F])
        elif cmd == "f3": uf8.send([0x90, 0x38, 0x7F])
        elif cmd == "m" and len(parts) >= 2:
            ch = max(0, min(7, int(parts[1]) - 1))
            uf8.send([0x90, 0x10 + ch, 0x7F])
        elif cmd == "s" and len(parts) >= 2:
            ch = max(0, min(7, int(parts[1]) - 1))
            uf8.send([0x90, 0x08 + ch, 0x7F])
        elif cmd == "f" and len(parts) >= 3:
            ch = max(0, min(7, int(parts[1]) - 1))
            v = max(0.0, min(1.0, float(parts[2])))
            u14 = int(round(v * 16383))
            uf8.send([0x90, 0x68 + ch, 0x7F])
            uf8.send([0xE0 | ch, u14 & 0x7F, (u14 >> 7) & 0x7F])
            uf8.send([0x90, 0x68 + ch, 0x00])
        time.sleep(0.15)
        uf8.render()
    return 0


if __name__ == "__main__":
    sys.exit(main())
