# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
"""QUAD-CAPTURE wire protocol, written independently of the C and Swift code, so the conformance spec does not inherit their bugs."""

ROLAND_HDR = bytes([0xF0, 0x41, 0x10, 0x00, 0x00, 0x56])
DT1, RQ1 = 0x12, 0x11


def checksum(body):
    return (128 - sum(body) % 128) % 128


def dt1(addr, data):
    body = bytes(addr) + bytes(data)
    return ROLAND_HDR + bytes([DT1]) + body + bytes([checksum(body), 0xF7])


def rq1(addr, size):
    sz = [(size >> 21) & 0x7F, (size >> 14) & 0x7F, (size >> 7) & 0x7F, size & 0x7F]
    body = bytes(addr) + bytes(sz)
    return ROLAND_HDR + bytes([RQ1]) + body + bytes([checksum(body), 0xF7])


def nibbles24(v):
    return [(v >> s) & 0xF for s in (20, 16, 12, 8, 4, 0)]


def hexs(b):
    return " ".join(f"{x:02X}" for x in b)


def unhex(s):
    return bytes.fromhex(s.replace(" ", ""))


# Preamp/compressor parameters: DT1 00 05 ch a3, one data byte.
PREAMP = {  # name: (a3, max, Roland label)
    "locut": (0x01, 1, "LO-CUT"),
    "phase": (0x02, 1, "PHASE"),
    "sens": (0x04, 108, "SENS"),
    "comp": (0x06, 1, "COMP (bypass off)"),
    "gate": (0x07, 50, "GATE"),
    "attack": (0x08, 25, "ATTACK"),
    "release": (0x09, 45, "RELEASE"),
    "threshold": (0x0A, 50, "THRESHOLD"),
    "ratio": (0x0B, 8, "RATIO"),
    "gain": (0x0C, 74, "GAIN"),
}

RATIO = ["1:1.0", "1:1.2", "1:1.5", "1:2.0", "1:2.8", "1:4.0", "1:8.0", "1:16", "1:INF"]
ATTACK = [0.2, 0.5, 1, 2, 4, 6, 8, 10] + list(range(15, 101, 5))
RELEASE = [10, 12, 15, 18] + list(range(20, 101, 5)) + list(range(110, 201, 10)) + list(range(220, 501, 20))
assert len(ATTACK) == 26 and len(RELEASE) == 46


def table_db(i):
    return "-INF" if i <= 0 else f"{i - 70}dB"


def display(name, v):
    """How Roland's control panel shows a raw value."""
    if name in ("locut", "phase", "comp"):
        return "ON" if v else "OFF"
    if name == "sens":
        return f"{v * 0.5:.1f}dB"
    if name == "gate":
        return "OFF" if v == 0 else table_db(v)
    if name in ("threshold", "gain"):
        return table_db(v + 20)
    if name == "ratio":
        return RATIO[v]
    if name == "attack":
        return f"{ATTACK[v]}ms"
    if name == "release":
        return f"{RELEASE[v]}ms"
    raise KeyError(name)


def preamp(name, ch, v):
    a3, hi, _ = PREAMP[name]
    assert 0 <= v <= hi
    return dt1([0x00, 0x05, ch, a3], [v])


def link(on):
    return dt1([0x00, 0x05, 0x00, 0x05], [1 if on else 0])


def mix(idx, raw):
    """Monitor level idx 0 Input 1, 1 Input 2, 2 Coax 3/4: 24-bit linear, 0x200000 = 0 dB."""
    assert 0 <= raw <= 0x7FFFFF
    return dt1([0x00, 0x06, idx, 0x08], nibbles24(raw))


def digital_in(auto):
    return dt1([0x00, 0x02, 0x00, 0x04], [1 if auto else 0])


def digital_out(src):
    return dt1([0x00, 0x03, 0x00, 0x00], [src])


def asens_mode(auto):
    return dt1([0x00, 0x02, 0x01, 0x00], [1 if auto else 0])


def asens_margin(v):
    return dt1([0x00, 0x02, 0x01, 0x01], [v])


def asens_button():
    return dt1([0x00, 0x02, 0x01, 0x02], [1])


def meters(on):
    return dt1([0x00, 0x0A, 0x00, 0x00], [1 if on else 0])


def initialize():
    return dt1([0x00, 0x00, 0x00, 0x02], [0])


def read_block():
    return rq1([0x01, 0x00, 0x00, 0x00], 0x3B)


BLOCK_REPLY_PREFIX = ROLAND_HDR + bytes([DT1, 0x01, 0x00, 0x00, 0x00])
METER_PREFIX = ROLAND_HDR + bytes([DT1, 0x00, 0x0A, 0x00, 0x01])

# Sample rate: vendor control request on endpoint 0.
def rate_setup(hz):
    """(setup packet, data) of the set-rate request."""
    setup = bytes([0x40, 0x03, 0x08, 0x00, 0x00, 0x00, 0x04, 0x00])
    return setup, bytes([0x40, hz & 0xFF, (hz >> 8) & 0xFF, (hz >> 16) & 0xFF])
