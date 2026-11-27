#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
"""Offline tests of the conformance tooling: a synthetic USBPcap capture of a device that
behaves exactly as specified must pass every case, and deviations must be caught."""
import json
import os
import struct
import sys
import tempfile

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "tools", "conformance"))
import compare  # noqa: E402
import make_spec  # noqa: E402
import protocol as P  # noqa: E402
import usbcap  # noqa: E402

FAILS = 0


def check(cond, what):
    global FAILS
    if not cond:
        FAILS += 1
        print("FAIL:", what)


# ---------------------------------------------------------------- synthetic USBPcap

def usbpcap_rec(irp, info, dev, ep, xfer, payload, stage=None):
    hdr = struct.pack("<HQIHBHHBBI", 27 + (stage is not None), irp, 0, 0x09 if xfer == 3 else 0x08,
                      info, 1, dev, ep, xfer, len(payload))
    return hdr + (bytes([stage]) if stage is not None else b"") + payload


def midi_packets(msg, cable=1):
    out, i = bytearray(), 0
    while len(msg) - i > 3:
        out += bytes([cable << 4 | 0x4]) + msg[i:i + 3]
        i += 3
    rest = msg[i:]
    out += bytes([cable << 4 | (4 + len(rest))]) + rest + bytes(3 - len(rest))
    return bytes(out)


class Recorder:
    """Builds the records a USBPcap capture of the device would hold."""

    def __init__(self, dev=5):
        self.recs, self.irp, self.dev = [], 1000, dev

    def add(self, t, rec):
        self.recs.append((t, rec))

    def sysex(self, t, d, msg, cable=1, chunk=16):
        pk = midi_packets(msg, cable)
        for k in range(0, len(pk), chunk):   # split across bulk transfers
            self.irp += 1
            if d == "out":
                self.add(t, usbpcap_rec(self.irp, 0, self.dev, 0x06, 3, pk[k:k + chunk]))
            else:
                self.add(t, usbpcap_rec(self.irp, 1, self.dev, 0x86, 3, pk[k:k + chunk]))

    def control_out(self, t, setup, data):
        self.irp += 1
        self.add(t, usbpcap_rec(self.irp, 0, self.dev, 0x00, 2, setup, stage=0))
        self.add(t, usbpcap_rec(self.irp, 0, self.dev, 0x00, 2, data, stage=1))
        self.add(t, usbpcap_rec(self.irp, 1, self.dev, 0x80, 2, b"", stage=2))

    def noise(self, t):
        self.sysex(t, "in", P.dt1([0, 0x0A, 0, 1], [0x7F, 0x7F] * 8))     # meter data
        self.irp += 1                                                       # iso audio
        self.add(t, usbpcap_rec(self.irp, 1, self.dev, 0x85, 0, bytes(64)))
        self.sysex(t, "in", P.dt1([0, 0x0A, 0, 1], [0, 0] * 8))


def pcap_bytes(recs):
    out = bytearray(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 249))
    for t, r in recs:
        out += struct.pack("<IIII", int(t), int(round((t % 1) * 1e6)), len(r), len(r)) + r
    return bytes(out)


def pcapng_bytes(recs):
    def block(btype, body):
        body += bytes((-len(body)) % 4)
        n = len(body) + 12
        return struct.pack("<II", btype, n) + body + struct.pack("<I", n)
    out = block(0x0A0D0D0A, struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1))
    opt = struct.pack("<HHB", 9, 1, 9) + bytes(3) + struct.pack("<HH", 0, 0)   # tsresol = ns
    out += block(1, struct.pack("<HHI", 249, 0, 65535) + opt)
    for t, r in recs:
        ts = int(round(t * 1e9))
        out += block(6, struct.pack("<IIIII", 0, ts >> 32, ts & 0xFFFFFFFF, len(r), len(r)) + r)
    return out


def device_session(spec, break_case=None, extra_case=None):
    """Traffic of a perfectly conforming device, optionally with one wrong and one extra message."""
    rec, session, t = Recorder(), {"cases": []}, 1_700_000_000.0
    other = Recorder(dev=9)                     # another USB device on the same hub
    other.sysex(t, "out", P.dt1([0, 5, 0, 4], [99]))
    rec.recs += other.recs
    for case in spec["cases"]:
        t0 = t
        t += 0.1
        for exp in case["expect"]:
            if exp["type"] == "control":
                rec.control_out(t, P.unhex(exp["setup"]), P.unhex(exp["data"]))
            elif "bytes" in exp:
                msg = P.unhex(exp["bytes"])
                if case["id"] == break_case:
                    msg = P.dt1(list(msg[7:11]), [msg[11] ^ 1] + list(msg[12:-2]))
                rec.sysex(t, exp["dir"], msg)
            else:
                pre = P.unhex(exp["prefix"])
                data = bytes(exp["length"] - len(pre) - 2)
                rec.sysex(t, exp["dir"], P.dt1(list(pre[7:11]), list(pre[11:]) + list(data)))
            t += 0.05
        if case["id"] == extra_case:
            rec.sysex(t, "out", P.dt1([0, 5, 1, 0x0D], [1]))
        rec.noise(t + 0.2)
        rec.sysex(t + 0.3, "out", P.meters(1))   # panel watchdog
        t += 1.0
        session["cases"].append({"id": case["id"], "t_start": t0, "t_end": t - 0.01})
        t += 0.5
    rec.recs.sort(key=lambda x: x[0])
    return rec.recs, session


def main():
    spec = json.loads(make_spec.render())
    check(make_spec.render() == open(make_spec.SPEC).read(), "spec.json is up to date (run make_spec.py)")
    ids = [c["id"] for c in spec["cases"]]
    check(len(ids) == len(set(ids)), "case ids unique")

    # Protocol encoder sanity against bytes confirmed elsewhere (libquad tests, hardware).
    check(P.hexs(P.meters(1)) == "F0 41 10 00 00 56 12 00 0A 00 00 01 75 F7", "meter DT1")
    check(P.hexs(P.read_block()) == "F0 41 10 00 00 56 11 01 00 00 00 00 00 00 3B 44 F7", "RQ1")
    check(P.rate_setup(48000)[1] == bytes([0x40, 0x80, 0xBB, 0x00]), "rate 48000")

    tmp = tempfile.mkdtemp()
    recs, session = device_session(spec)
    for name, data in (("cap.pcap", pcap_bytes(recs)), ("cap.pcapng", pcapng_bytes(recs))):
        path = os.path.join(tmp, name)
        open(path, "wb").write(data)
        events = usbcap.extract(path, 5)
        res, golden = compare.from_capture(spec, session, events)
        bad = {k: v for k, v in res.items() if v["status"] != "PASS"}
        check(not bad, f"{name}: conforming device passes all ({list(bad.items())[:2]})")
        # The golden file replays to the same verdicts.
        res2 = compare.from_golden(spec, golden)
        check(all(v["status"] == "PASS" for v in res2.values()), f"{name}: golden replay")

    # Auto device selection refuses ambiguity (two devices talk on EP 0x06).
    try:
        usbcap.extract(path, None)
        check(False, "ambiguous device detected")
    except SystemExit:
        pass

    recs, session = device_session(spec, break_case="sens-ch1-62", extra_case="gate-ch2-30")
    path = os.path.join(tmp, "bad.pcap")
    open(path, "wb").write(pcap_bytes(recs))
    res, _ = compare.from_capture(spec, session, usbcap.extract(path, 5))
    check(res["sens-ch1-62"]["status"] == "FAIL", "wrong value caught")
    check(res["sens-ch1-62"]["observed"][0]["bytes"].startswith("F0 41 10 00 00 56 12 00 05 00 04 3F"),
          "wrong value shown")
    check(res["gate-ch2-30"]["status"] == "EXTRA", "extra message caught")
    check(res["sens-ch1-108"]["status"] == "PASS", "neighbouring case unaffected")

    # Skipped cases and the parity matrix.
    session["cases"] = [c for c in session["cases"] if not c["id"].startswith("rate")]
    res, _ = compare.from_capture(spec, session, usbcap.extract(path, 5))
    check(res["rate-48000"]["status"] == "SKIP", "missing case is SKIP")
    a, b = os.path.join(tmp, "a.json"), os.path.join(tmp, "b.json")
    compare.write_results(a, "impl-a", res)
    compare.write_results(b, "impl-b", compare.from_golden(spec, {}))
    m = compare.matrix([a, b], spec)
    check("| preamp.sens | ❌ 5/6 (sens-ch1-62) | — |" in m, "matrix row:\n" + m)

    # State runs: transfer lengths plus the device's parameter block after each case.
    base = [0] * 36
    run = {"marker": [100.0, 101.0], "baseline": base, "cases": [], "transfers": [
        {"t": 100.5, "dev": 7, "pipe": 1, "dir": "out", "len": 24},   # block read: identifies device 7
        {"t": 100.6, "dev": 9, "pipe": 1, "dir": "out", "len": 24}]}  # another device
    def case(cid, lens, changes, other_dev_lens=()):
        nonlocal_t = run["cases"][-1]["t_end"] + 1 if run["cases"] else 102.0
        st = list((run["cases"][-1]["cache"] if run["cases"] else base))
        for i, v in changes.items():
            st[i] = v
        run["cases"].append({"id": cid, "t_start": nonlocal_t, "t_end": nonlocal_t + 0.5,
                             "cache": st, "rate": [0, 44100]})
        for n in lens:
            run["transfers"].append({"t": nonlocal_t + 0.1, "dev": 7, "pipe": 1, "dir": "out", "len": n})
        for n in other_dev_lens:
            run["transfers"].append({"t": nonlocal_t + 0.1, "dev": 9, "pipe": 1, "dir": "out", "len": n})

    case("sens-ch1-62", [20], {14: 62}, other_dev_lens=[449])
    case("sens-ch2-62", [20, 20], {24: 62})          # one message too many
    case("gain-ch1-74", [20], {21: 70})              # wrong value reported back
    case("mix-0-200000", [28], {32: 0x200000, 33: 0x200000})   # device couples Input 1/2
    case("mix-2-200000", [28], {34: 0x200000, 33: 0x100000})   # Coax must move alone
    case("link-1", [20], {11: 1, 9: 1})              # volatile field ignored
    res = compare.from_state(spec, run)
    check(res["sens-ch1-62"]["status"] == "PASS", f"state: clean case passes ({res['sens-ch1-62']})")
    check(res["sens-ch2-62"]["status"] == "FAIL", "state: extra transfer caught")
    check(res["gain-ch1-74"]["status"] == "FAIL", "state: wrong value caught")
    check(res["mix-0-200000"]["status"] == "PASS", "state: Input 1/2 coupling expected")
    check(res["mix-2-200000"]["status"] == "EXTRA", "state: side effect caught")
    check(res["link-1"]["status"] == "PASS", "state: volatile field ignored")
    check(res["rate-48000"]["status"] == "SKIP", "state: case not run is SKIP")

    if FAILS:
        sys.exit(1)
    print(f"conformance tooling tests passed ({len(spec['cases'])} spec cases)")


if __name__ == "__main__":
    main()
