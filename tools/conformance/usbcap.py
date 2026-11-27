#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
"""Extract QUAD-CAPTURE control traffic from a USBPcap capture (Windows; pcap or pcapng,
link type 249), with no Wireshark dependency.

    python3 tools/conformance/usbcap.py capture.pcap [--device N] > events.jsonl

Events (one JSON object per line, time-ordered, t = seconds since the epoch):
  {"t", "dir": "out"|"in", "type": "sysex", "cable": c, "bytes": "F0 …"}   USB-MIDI bulk 0x06/0x86
  {"t", "dir": "out"|"in", "type": "control", "setup": "…", "data": "…"}   vendor requests on EP0
Isochronous audio and standard requests are skipped.
"""
import json
import struct
import sys

LINKTYPE_USBPCAP = 249
URB_BULK_OR_INTERRUPT = 0x09
XFER_CONTROL, XFER_BULK = 2, 3
STAGE_SETUP, STAGE_DATA, STAGE_COMPLETE = 0, 1, 3


# ---------------------------------------------------------------- pcap / pcapng readers

def read_packets(path):
    """Yield (timestamp, linktype, data)."""
    with open(path, "rb") as f:
        raw = f.read()
    magic = raw[:4]
    if magic == b"\x0a\x0d\x0d\x0a":
        yield from _pcapng(raw)
    elif magic in (b"\xd4\xc3\xb2\xa1", b"\xa1\xb2\xc3\xd4", b"\x4d\x3c\xb2\xa1", b"\xa1\xb2\x3c\x4d"):
        yield from _pcap(raw)
    else:
        raise ValueError(f"{path}: not a pcap or pcapng file")


def _pcap(raw):
    le = raw[:4] in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1")
    e = "<" if le else ">"
    nano = raw[:4] in (b"\x4d\x3c\xb2\xa1", b"\xa1\xb2\x3c\x4d")
    linktype = struct.unpack(e + "I", raw[20:24])[0] & 0x0FFFFFFF
    off = 24
    while off + 16 <= len(raw):
        sec, frac, incl, _ = struct.unpack(e + "IIII", raw[off:off + 16])
        off += 16
        yield sec + frac / (1e9 if nano else 1e6), linktype, raw[off:off + incl]
        off += incl


def _pcapng(raw):
    off, e = 0, "<"
    ifaces = []  # (linktype, ticks per second)
    while off + 12 <= len(raw):
        btype = struct.unpack(e + "I", raw[off:off + 4])[0]
        if btype == 0x0A0D0D0A:  # section header: byte order
            e = "<" if raw[off + 8:off + 12] == b"\x4d\x3c\x2b\x1a" else ">"
            ifaces = []
        blen = struct.unpack(e + "I", raw[off + 4:off + 8])[0]
        if blen < 12:
            break
        body = raw[off + 8:off + blen - 4]
        if btype == 1:  # interface description
            linktype = struct.unpack(e + "H", body[0:2])[0]
            res = 1e6
            o = 8
            while o + 4 <= len(body):
                code, olen = struct.unpack(e + "HH", body[o:o + 4])
                if code == 0:
                    break
                if code == 9 and olen >= 1:
                    v = body[o + 4]
                    res = 2 ** (v & 0x7F) if v & 0x80 else 10 ** v
                o += 4 + ((olen + 3) & ~3)
            ifaces.append((linktype, res))
        elif btype == 6:  # enhanced packet
            iface, hi, lo, cap = struct.unpack(e + "IIII", body[0:16])
            linktype, res = ifaces[iface]
            yield ((hi << 32) | lo) / res, linktype, body[20:20 + cap]
        off += blen


# ---------------------------------------------------------------- USBPcap records

def usbpcap(data):
    """Parse a USBPcap record: dict with the header fields and payload."""
    if len(data) < 27:
        return None
    (hlen, irp, status, func, info, bus, dev, ep, xfer, dlen) = struct.unpack("<HQIHBHHBBI", data[:27])
    r = dict(irp=irp, status=status, function=func, completion=bool(info & 1), bus=bus,
             device=dev, endpoint=ep, transfer=xfer, payload=data[hlen:hlen + dlen])
    if xfer == XFER_CONTROL and len(data) >= 28:
        r["stage"] = data[27]
    return r


# ---------------------------------------------------------------- USB-MIDI SysEx reassembly

class SysexAssembler:
    def __init__(self):
        self.buf = {}

    def feed(self, key, pkts):
        """Feed 4-byte USB-MIDI event packets; return completed (cable, bytes) messages."""
        done = []
        for i in range(0, len(pkts) - 3, 4):
            cable, cin = pkts[i] >> 4, pkts[i] & 0x0F
            b = pkts[i + 1:i + 4]
            k = (key, cable)
            if cin == 0x4:
                if b[0] == 0xF0:
                    self.buf[k] = bytearray()
                if k in self.buf:
                    self.buf[k] += b
            elif cin in (0x5, 0x6, 0x7):
                n = cin - 4
                if k in self.buf or b[0] == 0xF0:
                    msg = self.buf.pop(k, bytearray()) + b[:n]
                    if msg[:1] == b"\xf0" and msg[-1:] == b"\xf7":
                        done.append((cable, bytes(msg)))
        return done


def hexs(b):
    return " ".join(f"{x:02X}" for x in b)


def extract(path, device=None, midi_out=0x06, midi_in=0x86):
    """Return the event list (see module doc) for one QUAD-CAPTURE in the capture."""
    recs = []
    for t, linktype, data in read_packets(path):
        if linktype != LINKTYPE_USBPCAP:
            continue
        r = usbpcap(data)
        if r:
            r["t"] = t
            recs.append(r)

    if device is None:
        # The device that carries USB-MIDI on the QUAD-CAPTURE's endpoints.
        devs = {(r["bus"], r["device"]) for r in recs
                if r["transfer"] == XFER_BULK and r["endpoint"] in (midi_out, midi_in) and r["payload"]}
        if len(devs) > 1:
            raise SystemExit(f"several candidate devices {sorted(devs)}: pass --device")
        target = devs.pop() if devs else None
    else:
        target = next(((r["bus"], r["device"]) for r in recs if r["device"] == device), None)

    events, asm, ctl = [], SysexAssembler(), {}
    for r in recs:
        if target is None or (r["bus"], r["device"]) != target:
            continue
        p = r["payload"]
        if r["transfer"] == XFER_BULK and p:
            if r["endpoint"] == midi_out and not r["completion"]:
                d = "out"
            elif r["endpoint"] == midi_in and r["completion"]:
                d = "in"
            else:
                continue
            for cable, msg in asm.feed(d, p):
                events.append(dict(t=r["t"], dir=d, type="sysex", cable=cable, bytes=hexs(msg)))
        elif r["transfer"] == XFER_CONTROL:
            stage = r.get("stage")
            if stage == STAGE_SETUP and len(p) >= 8 and (p[0] & 0x60) == 0x40:  # vendor requests
                ev = dict(t=r["t"], dir="in" if p[0] & 0x80 else "out", type="control",
                          setup=hexs(p[:8]), data="")
                if ev["dir"] == "out" and len(p) > 8:   # some USBPcap versions append OUT data
                    ev["data"] = hexs(p[8:])
                ctl[r["irp"]] = ev
                events.append(ev)
            elif stage in (STAGE_DATA, STAGE_COMPLETE) and r["irp"] in ctl and p:
                ev = ctl[r["irp"]]
                # OUT data travels with the request, IN data with the completion; take it once.
                if (ev["dir"] == "out") != r["completion"] and not ev["data"]:
                    ev["data"] = hexs(p)
    events.sort(key=lambda e: e["t"])
    return events


def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("--device", type=int, help="USB device address (default: auto)")
    a = ap.parse_args()
    for ev in extract(a.capture, a.device):
        print(json.dumps(ev))


if __name__ == "__main__":
    main()
