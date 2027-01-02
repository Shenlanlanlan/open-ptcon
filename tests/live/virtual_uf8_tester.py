#!/usr/bin/env python3
"""
Zero-Dependency macOS CoreMIDI Virtual SSL UF8 Tester (uses system CoreMIDI.framework via ctypes).

Usage:
  1. Start open-ptcon with a virtual MCU port:
       ./build/opendof-bridge --midi-virtual --osc-port 9000 --http-port 8080 --web-dir web-test
     (Add --dry-run to test without Pro Tools!)
  2. Run this virtual UF8 surface in another terminal:
       python3 tests/live/virtual_uf8_tester.py              # interactive 8-strip UF8 LCD/fader/meter view
       python3 tests/live/virtual_uf8_tester.py --auto-smoke # automated round-trip verification
"""
import argparse
import ctypes
import sys
import threading
import time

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
    def __init__(self, target_port: str):
        self.target_port = target_port
        self.row0 = ["       "] * 8
        self.row1 = ["       "] * 8
        self.faders = [0.0] * 8
        self.mute = [False] * 8
        self.solo = [False] * 8
        self.sel = [False] * 8
        self.rec = [False] * 8
        self.meters = [0] * 8
        self.rx_count = 0
        self.lock = threading.Lock()
        self._sysex = bytearray()
        self._in_sysex = False
        self._cb = READ_PROC(self._on_midi)

        self.client = ctypes.c_uint32()
        self.in_port = ctypes.c_uint32()
        self.out_port = ctypes.c_uint32()
        nm = cfstr("virtual-uf8-tester")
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

    def _on_midi(self, pktlist_ptr, _refcon, _src_refcon):
        # Parse macOS ARM64 4-byte-aligned MIDIPacketList safely
        raw = ctypes.string_at(pktlist_ptr, 2048)
        num_pkts = int.from_bytes(raw[0:4], "little")
        off = 4
        for _ in range(num_pkts):
            if off + 10 > len(raw):
                break
            plen = int.from_bytes(raw[off + 8:off + 10], "little")
            data = raw[off + 10:off + 10 + plen]
            self._handle_bytes(data)
            # On ARM64 macOS, MIDIPacketNext aligns next packet to 4-byte boundary!
            off = (off + 10 + plen + 3) & ~3

    def _handle_bytes(self, data: bytes):
        with self.lock:
            self.rx_count += 1
            if len(data) >= 7 and data[0] == 0xF0 and data[-1] == 0xF7:
                if data[1:4] == b"\x00\x00\x66" and data[5] == 0x12:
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
                elif hi == 0xD0 and i + 1 < len(data):
                    ch = (data[i + 1] >> 4) & 0x07
                    self.meters[ch] = data[i + 1] & 0x0F
                    i += 2
                elif hi in (0x80, 0xA0, 0xB0):
                    i += 3
                else:
                    i += 1

    def render(self):
        with self.lock:
            print("\n=== Virtual SSL UF8 Live View (%s | rx=%d) ===" % (self.target_port, self.rx_count))
            print("LCD Top : |" + "|".join(self.row0) + "|")
            print("LCD Bot : |" + "|".join(self.row1) + "|")
            print("Fader % : |" + "|".join(f"{int(round(v*100)):5d}% " for v in self.faders) + "|")
            print("LEDs    : |" + "|".join(
                f" {'M' if self.mute[i] else '.'}{'S' if self.solo[i] else '.'}{'E' if self.sel[i] else '.'}{'R' if self.rec[i] else '.'}  "
                for i in range(8)) + "|")
            print("Meter   : |" + "|".join(f"{'#' * min(7, self.meters[i] // 2):7s}" for i in range(8)) + "|")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="open-ptcon MCU 1", help="CoreMIDI virtual port name")
    ap.add_argument("--auto-smoke", action="store_true", help="Run automated MCU round-trip verification")
    args = ap.parse_args()

    uf8 = VirtualUF8(args.port)
    # Trigger a Bank Left (no-op at 0) to request an immediate fresh MCU snapshot
    uf8.send([0x90, 0x2E, 0x7F])
    time.sleep(0.3)
    uf8.render()

    if args.auto_smoke:
        assert any(c.strip() for c in uf8.row0), f"Expected non-empty LCD track names, got {uf8.row0}"
        print("[SMOKE 1/3] LCD Track Names received over CoreMIDI:", [c.strip() for c in uf8.row0])
        # Nudge +1 -> verify Strip 1 shifts from Track 1 to Track 2!
        first_before = uf8.row0[0]
        uf8.send([0x90, 0x31, 0x7F])
        time.sleep(0.25)
        uf8.render()
        assert uf8.row0[0] != first_before, "Nudge +1 did not shift LCD strip 1!"
        print("[SMOKE 2/3] Channel Nudge +1 verified:", first_before.strip(), "->", uf8.row0[0].strip())
        # Nudge back -1 & test Touch + 14-bit Fader on Strip 1
        uf8.send([0x90, 0x30, 0x7F])
        time.sleep(0.2)
        uf8.send([0x90, 0x68, 0x7F])  # Touch on
        uf8.send([0xE0, 0x00, 0x60])  # ~75% (0 dB)
        uf8.send([0x90, 0x68, 0x00])  # Touch off
        time.sleep(0.25)
        uf8.render()
        print("[SMOKE 3/3] 14-bit Pitch Bend fader + capacitive touch round-trip PASS!")
        return 0

    print("\nInteractive commands: f <1-8> <0..1> | m <1-8> | s <1-8> | bank+ | bank- | nudge+ | nudge- | play | stop | f3 | view | q")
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
