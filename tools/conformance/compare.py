#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
"""Check one implementation's USB traffic against tests/conformance/spec.json, and build the
parity matrix across implementations.

From a capture (session log plus pcap):
    compare.py capture --session session.json --pcap capture.pcap --name other-driver \\
        [--results out.json] [--golden tests/conformance/golden/other-driver.json]
From recorded traffic per case (a golden file, or our encoder's output from `make test`):
    compare.py golden golden.json --name quadsilicon-panel [--results out.json]
Parity matrix from several result files:
    compare.py matrix results/*.json [-o parity.md]

Per case: PASS (all expected messages, in order, nothing else), EXTRA (all expected plus other
control traffic), FAIL (something missing or different), SKIP (not run / not supported).
Meter data, the panel's periodic meter enable and parameter-block reads, and rate polls are
background noise and ignored unless the case expects them.
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
import protocol as P  # noqa: E402
import usbcap  # noqa: E402

ROOT = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", ".."))
SPEC = os.path.join(ROOT, "tests", "conformance", "spec.json")

NOISE_SYSEX_PREFIXES = [
    P.hexs(P.METER_PREFIX),            # meter data
    P.hexs(P.meters(1)),               # meter (re-)enable
    P.hexs(P.read_block()),            # block read and its reply
    P.hexs(P.BLOCK_REPLY_PREFIX),
]
NOISE_CONTROL_SETUPS = ["C0 03 01 00 00 00 04 00"]   # rate poll


def load_spec(path=SPEC):
    return json.load(open(path))


def matches(exp, ev):
    if exp["type"] != ev["type"] or exp["dir"] != ev["dir"]:
        return False
    if exp["type"] == "sysex":
        if ev.get("cable", 1) != exp.get("cable", 1):
            return False
        if "bytes" in exp:
            return ev["bytes"] == exp["bytes"]
        return ev["bytes"].startswith(exp["prefix"]) and len(P.unhex(ev["bytes"])) == exp["length"]
    return ev["setup"] == exp["setup"] and ("data" not in exp or ev["data"] == exp["data"])


def is_noise(ev):
    if ev["type"] == "sysex":
        return ev.get("cable", 1) != 1 or any(ev["bytes"].startswith(p) for p in NOISE_SYSEX_PREFIXES)
    return ev["setup"] in NOISE_CONTROL_SETUPS


def judge(case, events):
    """Match a case's expected messages (in order) against the traffic seen for it."""
    used, missing, i = set(), [], 0
    for exp in case["expect"]:
        j = next((k for k in range(i, len(events)) if matches(exp, events[k])), None)
        if j is None:
            missing.append(exp)
        else:
            used.add(j)
            i = j + 1
    extra = [e for k, e in enumerate(events) if k not in used and not is_noise(e)]
    status = "FAIL" if missing else ("EXTRA" if extra else "PASS")
    r = {"status": status}
    if missing:
        r["missing"] = missing
        r["observed"] = [e for e in events if not is_noise(e)][:12]
    if extra:
        r["extra"] = extra[:12]
    return r


def strip(ev):
    return {k: v for k, v in ev.items() if k != "t"}


def from_capture(spec, session, events):
    """Segment the capture by the harness's per-case timestamps."""
    out, golden = {}, {}
    runs = {c["id"]: c for c in session["cases"]}
    for case in spec["cases"]:
        run = runs.get(case["id"])
        if not run or run.get("skipped"):
            out[case["id"]] = {"status": "SKIP", "reason": (run or {}).get("note", "not run")}
            continue
        seg = [e for e in events if run["t_start"] <= e["t"] <= run["t_end"]]
        out[case["id"]] = judge(case, seg)
        if run.get("note"):
            out[case["id"]]["note"] = run["note"]
        golden[case["id"]] = [strip(e) for e in seg if not is_noise(e) or
                              any(matches(x, e) for x in case["expect"])]
    return out, golden


def from_golden(spec, golden, outgoing_only=False):
    """Judge recorded per-case traffic. outgoing_only: the recording has no device replies
    (an encoder's output), so only the host-to-device expectations apply."""
    out = {}
    for case in spec["cases"]:
        if case["id"] not in golden or golden[case["id"]] is None:
            out[case["id"]] = {"status": "SKIP", "reason": "not supported"}
            continue
        if outgoing_only:
            case = dict(case, expect=[e for e in case["expect"] if e["dir"] == "out"])
        out[case["id"]] = judge(case, golden[case["id"]])
    return out


# ---------------------------------------------------------------- state runs
#
# When a driver's USB traffic cannot be captured, a state run records the device's parameter
# block after each case, plus the transfer lengths. Byte content is not seen: a case passes when exactly the expected OUT transfers
# (by length) went out and the device then reports the expected value and nothing else changed.

CACHE = {"digital_in": 6, "asens_mode": 7, "asens_margin": 8, "digital_out": 10, "link": 11}
CH_BASE, CH_STRIDE = 12, 10
CH_FIELDS = ["locut", "phase", "sens", "comp", "gate", "attack", "release", "threshold", "ratio", "gain"]
MIX_BASE, RATE_FIELD = 32, 4
RATE_INDEX = {44100: 0, 48000: 1, 96000: 2, 192000: 3}
VOLATILE = {0, 9}   # driver change flags / auto-sens status: move on any write


def usb_midi_len(n):
    return 4 * -(-n // 3)


def expected_state(action):
    """{cache index: value} a case should leave behind, and indices allowed to move as side effects."""
    op, v = action["op"], action.get("value")
    if op == "set":
        return {CH_BASE + CH_STRIDE * action["channel"] + CH_FIELDS.index(action["param"]): v}, set()
    if op in CACHE:
        return {CACHE[op]: v}, set()
    if op == "mix":
        i = action["index"]
        if i < 2:   # the device itself sets Input 1 and 2 together on a single SetVol (hardware, Mac)
            return {MIX_BASE: action["raw"], MIX_BASE + 1: action["raw"]}, set()
        return {MIX_BASE + i: action["raw"]}, set()
    if op == "rate":
        return {RATE_FIELD: RATE_INDEX[action["hz"]]}, set()
    if op == "asens_button":   # the device measures and sets SENS itself
        return {}, {CH_BASE + 2, CH_BASE + CH_STRIDE + 2}
    return {}, set()


def from_state(spec, run):
    t0, t1 = run["marker"]
    marker = [x for x in run["transfers"] if x["dir"] == "out" and x["len"] == 24 and t0 - 0.1 <= x["t"] <= t1]
    if not marker:
        raise SystemExit("no block read found in the transfer log: cannot tell which device is the QUAD-CAPTURE")
    dev = marker[0]["dev"]
    outs = [x for x in run["transfers"] if x["dev"] == dev and x["dir"] == "out"]
    runs = {c["id"]: c for c in run["cases"]}
    before, last = {}, run["baseline"]        # state before each case, in the order they ran
    for c in run["cases"]:
        before[c["id"]] = last
        last = c.get("cache", last)
    out = {}
    for case in spec["cases"]:
        c = runs.get(case["id"])
        if not c or c.get("skipped"):
            out[case["id"]] = {"status": "SKIP", "reason": (c or {}).get("note", "not run")}
            continue
        want_len = [usb_midi_len(len(P.unhex(e["bytes"]))) for e in case["expect"]
                    if e["dir"] == "out" and e["type"] == "sysex"]
        seen_len = [x["len"] for x in outs if c["t_start"] - 0.05 <= x["t"] <= c["t_end"] + 0.25]
        want, side = expected_state(case["action"])
        state, prev = c["cache"], before[c["id"]]
        r = {"status": "PASS", "method": "state+etw (no payload)"}
        problems, extra = [], []
        if want_len != seen_len:
            problems.append(f"OUT transfers {seen_len}, expected {want_len}")
        for i, v in want.items():
            if state[i] != v:
                problems.append(f"device reports field {i} = {state[i]}, expected {v}")
        if case["action"]["op"] == "rate" and c["rate"][1] != case["action"]["hz"]:
            problems.append(f"driver rate {c['rate'][1]}, expected {case['action']['hz']}")
        for i, (a, b) in enumerate(zip(prev, state)):
            if a != b and i not in want and i not in side and i not in VOLATILE:
                extra.append(f"field {i} also changed: {a} -> {b}")
        if problems:
            r.update(status="FAIL", missing=[{"bytes": p} for p in problems])
        elif extra:
            r.update(status="EXTRA", extra=[{"dir": "state", "bytes": e} for e in extra])
        out[case["id"]] = r
    return out


def summary(name, results):
    n = {}
    for r in results.values():
        n[r["status"]] = n.get(r["status"], 0) + 1
    return f"{name}: " + ", ".join(f"{n[k]} {k}" for k in ("PASS", "EXTRA", "FAIL", "SKIP") if k in n)


def matrix(result_files, spec):
    impls = [json.load(open(f)) for f in result_files]
    feats = []
    for c in spec["cases"]:
        if c["feature"] not in feats:
            feats.append(c["feature"])
    lines = ["| Feature | " + " | ".join(r["implementation"] for r in impls) + " |",
             "|---|" + "---|" * len(impls)]
    for f in feats:
        ids = [c["id"] for c in spec["cases"] if c["feature"] == f]
        cells = []
        for r in impls:
            st = [r["cases"].get(i, {"status": "SKIP"})["status"] for i in ids]
            run = [s for s in st if s != "SKIP"]
            ok = sum(s == "PASS" for s in run)
            if not run:
                cells.append("—")
            elif ok == len(run):
                cells.append(f"✅ {ok}/{len(ids)}")
            else:
                bad = [i for i, s in zip(ids, st) if s in ("FAIL", "EXTRA")]
                cells.append(f"❌ {ok}/{len(ids)} ({', '.join(bad[:3])}{'…' if len(bad) > 3 else ''})")
        lines.append(f"| {f} | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def write_results(path, name, results):
    if path:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        json.dump({"implementation": name, "cases": results}, open(path, "w"), indent=1)


def print_failures(results):
    for cid, r in results.items():
        if r["status"] in ("FAIL", "EXTRA"):
            print(f"  {r['status']} {cid}")
            for m in r.get("missing", []):
                print(f"    missing  {m.get('bytes') or m.get('prefix') or m.get('setup')}")
            for e in r.get("observed", []):
                print(f"    observed {e['dir']} {e.get('bytes') or e.get('setup') + ' / ' + e.get('data', '')}")
            for e in r.get("extra", []):
                print(f"    extra    {e['dir']} {e.get('bytes') or e.get('setup') + ' / ' + e.get('data', '')}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--spec", default=SPEC)
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("capture")
    c.add_argument("--session", required=True)
    c.add_argument("--pcap", required=True)
    c.add_argument("--name", required=True)
    c.add_argument("--device", type=int)
    c.add_argument("--results")
    c.add_argument("--golden", help="write the per-case traffic seen, for offline checks")
    g = sub.add_parser("golden")
    g.add_argument("file")
    g.add_argument("--name", required=True)
    g.add_argument("--results")
    g.add_argument("--outgoing-only", action="store_true", help="no device replies in the recording")
    s = sub.add_parser("state", help="judge a state run")
    s.add_argument("file")
    s.add_argument("--name", required=True)
    s.add_argument("--results")
    m = sub.add_parser("matrix")
    m.add_argument("results", nargs="+")
    m.add_argument("-o", "--output")
    a = ap.parse_args()
    spec = load_spec(a.spec)

    if a.cmd == "matrix":
        text = matrix(a.results, spec)
        if a.output:
            open(a.output, "w").write(text)
        print(text, end="")
        return 0

    if a.cmd == "capture":
        session = json.load(open(a.session))
        events = usbcap.extract(a.pcap, a.device)
        results, golden = from_capture(spec, session, events)
        if a.golden:
            os.makedirs(os.path.dirname(os.path.abspath(a.golden)), exist_ok=True)
            json.dump({"implementation": a.name, "source": os.path.basename(a.pcap), "cases": golden},
                      open(a.golden, "w"), indent=1)
    elif a.cmd == "state":
        results = from_state(spec, json.load(open(a.file)))
    else:
        golden = json.load(open(a.file))
        results = from_golden(spec, golden["cases"] if "cases" in golden else golden, a.outgoing_only)

    write_results(a.results, a.name, results)
    print(summary(a.name, results))
    print_failures(results)
    return 1 if any(r["status"] == "FAIL" for r in results.values()) else 0


if __name__ == "__main__":
    sys.exit(main())
