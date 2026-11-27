#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
"""Generate tests/conformance/spec.json: one case per feature/value, with the action that
triggers it and the USB traffic every driver must produce for it.

    python3 tools/conformance/make_spec.py          # rewrite the spec
    python3 tools/conformance/make_spec.py --check  # fail if the checked-in spec is stale

Case fields:
  id           unique, stable name
  feature      group shown in the parity matrix
  action       machine-readable: {"op": "set", "param": ..., "channel": ..., "value": ...},
               {"op": "mix", "index": i, "raw": v}, {"op": "read"}, {"op": "rate", "hz": n}, ...
  instruction  what an operator does in Roland's control panel to trigger it
  expect       ordered list of USB messages that must appear (others may be reported as extra):
               {"dir": "out"|"in", "type": "sysex", "cable": 1, "bytes": "F0 …"}
               {"dir": "in", "type": "sysex", "cable": 1, "prefix": "F0 …", "length": n}
               {"dir": "out", "type": "control", "setup": "40 03 …", "data": "40 80 BB 00"}
  destructive  true if it changes the device beyond the setting itself (factory reset)
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
import protocol as P  # noqa: E402

SPEC = os.path.join(os.path.dirname(__file__), "..", "..", "tests", "conformance", "spec.json")


def sysex_out(b):
    return {"dir": "out", "type": "sysex", "cable": 1, "bytes": P.hexs(b)}


def cases():
    out = []

    def add(id, feature, action, instruction, expect, **extra):
        out.append(dict(id=id, feature=feature, action=action, instruction=instruction,
                        expect=expect, **extra))

    # Read-back first: the panel does it on open, and it gives the device's starting state.
    add("read-block", "read-back", {"op": "read"},
        "Open the QUAD-CAPTURE Control Panel (or press its refresh) and wait 3 s.",
        [sysex_out(P.read_block()),
         {"dir": "in", "type": "sysex", "cable": 1, "prefix": P.hexs(P.BLOCK_REPLY_PREFIX), "length": 72}])

    values = {
        "locut": [1, 0], "phase": [1, 0], "sens": [62, 108, 0], "comp": [1, 0],
        "gate": [30, 50, 0], "attack": [0, 25, 5], "release": [0, 45, 20],
        "threshold": [0, 50, 30], "ratio": [0, 8, 4], "gain": [74, 0, 50],
    }
    for ch in (0, 1):
        for name, vals in values.items():
            for v in vals:
                label = P.PREAMP[name][2]
                add(f"{name}-ch{ch + 1}-{v}", f"preamp.{name}",
                    {"op": "set", "param": name, "channel": ch, "value": v},
                    f"INPUT {ch + 1}: set {label} to {P.display(name, v)}.",
                    [sysex_out(P.preamp(name, ch, v))])
    for on in (1, 0):
        add(f"link-{on}", "preamp.link", {"op": "link", "value": on},
            f"Turn STEREO LINK {'on' if on else 'off'}.", [sysex_out(P.link(on))])

    names = ["INPUT 1", "INPUT 2", "COAX(3/4)"]
    for idx in range(3):
        for raw, what in ((0x200000, "0.0 dB"), (0x100000, "-6.0 dB"), (0, "-INF"), (0x7FFFFF, "maximum")):
            add(f"mix-{idx}-{raw:06x}", "mixer.level", {"op": "mix", "index": idx, "raw": raw},
                f"MIXER: set {names[idx]} to {what}.", [sysex_out(P.mix(idx, raw))])

    for auto in (0, 1):
        add(f"digital-in-{auto}", "digital.in", {"op": "digital_in", "value": auto},
            f"Set DIGITAL INPUT to {'AUTO' if auto else 'OFF'}.", [sysex_out(P.digital_in(auto))])
    for src, what in ((1, "WAVE OUT 1-2"), (2, "WAVE OUT 3-4"), (0, "DIRECT MIX")):
        add(f"digital-out-{src}", "digital.out", {"op": "digital_out", "value": src},
            f"Set the digital output (OUTPUT SELECT) to {what}.", [sysex_out(P.digital_out(src))])

    for auto in (0, 1):
        add(f"asens-mode-{auto}", "autosens.mode", {"op": "asens_mode", "value": auto},
            f"Set AUTO-SENS mode to {'AUTO' if auto else 'MANUAL'}.", [sysex_out(P.asens_mode(auto))])
    for m in (6, 12, 0):
        add(f"asens-margin-{m}", "autosens.margin", {"op": "asens_margin", "value": m},
            f"Set the AUTO-SENS margin to {-m} dB.", [sysex_out(P.asens_margin(m))])
    add("asens-button", "autosens.start", {"op": "asens_button"},
        "Press AUTO-SENS in the control panel, wait for it to finish.",
        [sysex_out(P.asens_button()),
         {"dir": "in", "type": "sysex", "cable": 1, "prefix": P.hexs(P.dt1([0, 2, 1, 3], [])[:-2]), "length": 14}])

    add("meters-on", "meters", {"op": "meters", "value": 1},
        "Close the control panel, open it again and leave it open with audio playing for 5 s.",
        [sysex_out(P.meters(1)),
         {"dir": "in", "type": "sysex", "cable": 1, "prefix": P.hexs(P.METER_PREFIX), "length": 29}])

    for hz in (48000, 96000, 192000, 44100):
        setup, data = P.rate_setup(hz)
        add(f"rate-{hz}", "rate", {"op": "rate", "hz": hz},
            f"Set the sample rate to {hz} Hz (Windows Sound settings or the driver settings).",
            [{"dir": "out", "type": "control", "setup": P.hexs(setup), "data": P.hexs(data)}])

    add("initialize", "initialize", {"op": "initialize"},
        "Menu: Initialize (factory reset). This resets every setting on the device.",
        [sysex_out(P.initialize())], destructive=True)
    return out


def render():
    spec = {
        "about": "Generated by tools/conformance/make_spec.py from tools/conformance/protocol.py. Do not edit.",
        "device": {"vid": "0582", "pid": "012f", "midi_out_ep": "06", "midi_in_ep": "86"},
        "cases": cases(),
    }
    return json.dumps(spec, indent=1) + "\n"


if __name__ == "__main__":
    text = render()
    path = os.path.normpath(SPEC)
    if "--check" in sys.argv:
        cur = open(path).read() if os.path.exists(path) else ""
        if cur != text:
            sys.exit(f"{path} is stale: run python3 tools/conformance/make_spec.py")
        print("spec up to date")
    else:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, "w").write(text)
        print(f"wrote {path}: {len(cases())} cases")
