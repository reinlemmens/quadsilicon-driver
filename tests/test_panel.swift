// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// Offline checks for the panel's parameter encoding and its parsing of device messages
// (built with Params.swift, Incoming.swift and Device.swift).
import Foundation

func check(_ cond: Bool, _ what: String) {
    if !cond { print("FAIL: \(what)"); exit(1) }
}

@main struct PanelTests {
    static func main() {
        // Known-good message from tests/test_libquad.c: DT1 meter on.
        let meter = ControlLink.dt1Bytes(DeviceWrite(address: [0x00, 0x0A, 0x00, 0x00], data: [1]))
        check(meter == [0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x12, 0x00, 0x0A, 0x00, 0x00, 0x01, 0x75, 0xF7],
              "meter DT1 \(Hex.string(meter))")
        // Preamp address layout 00 05 ch param.
        check(Param.threshold.write(channel: 1, value: 30).address == [0x00, 0x05, 0x01, 0x0A], "threshold address")
        check(Param.sens.write(channel: 0, value: 108).data == [108], "sens data")
        // Mix: 0 dB = 0x200000 -> nibbles 2 0 0 0 0 0; -inf = 0; max clamps to 0x7FFFFF.
        check(Param.mix(0, db: 0).data == [2, 0, 0, 0, 0, 0], "mix 0 dB")
        check(Param.mix(2, db: -.infinity).data == [0, 0, 0, 0, 0, 0], "mix -inf")
        check(Param.mix(1, db: 40).data == [7, 15, 15, 15, 15, 15], "mix clamp")
        check(Param.mix(1, db: -6).address == [0x00, 0x06, 0x01, 0x08], "mix address")
        check(abs(Double(Tables.mixRaw(-6)) / Double(0x200000) - pow(10, -6.0 / 20)) < 1e-6, "mix -6 dB")
        // Tables from the Roland control panel.
        check(Tables.ratio.count == 9 && Tables.attackMs.count == 26 && Tables.releaseMs.count == 46, "table sizes")
        check(Tables.gateDb(0) == -.infinity && Tables.gateDb(50) == -20, "gate dB")
        check(Tables.thresholdDb(0) == -50 && Tables.thresholdDb(50) == 0, "threshold dB")
        check(Tables.gainDb(50) == 0 && Tables.gainDb(74) == 24, "gain dB")
        check(Tables.sensDb(108) == 54, "sens dB")
        // Apply-all covers link + 2 x 10 channel params + 3 mix levels + 4 device settings.
        check(PanelState().allWrites.count == 28, "apply-all count")
        writes()
        incoming()
        conformance()
        print("panel tests passed")
    }
}

func dt1(_ w: DeviceWrite) -> [UInt8] { ControlLink.dt1Bytes(w) }

func writes() {
    check(dt1(Param.initialize) == [0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x12, 0x00, 0x00, 0x00, 0x02, 0x00, 0x7E, 0xF7],
          "initialize DT1")
    check(Param.digitalIn(true) == DeviceWrite(address: [0, 2, 0, 4], data: [1]), "digital in")
    check(Param.digitalOut(2) == DeviceWrite(address: [0, 3, 0, 0], data: [2]), "digital out")
    check(Param.digitalOut(9).data == [2], "digital out clamp")
    check(Param.autoSensMode(false) == DeviceWrite(address: [0, 2, 1, 0], data: [0]), "auto-sens mode")
    check(Param.autoSensMargin(12) == DeviceWrite(address: [0, 2, 1, 1], data: [12]), "auto-sens margin")
    check(Param.autoSensButton == DeviceWrite(address: [0, 2, 1, 2], data: [1]), "auto-sens button")
    check(Incoming.readRequest == [0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x11] + [1, 0, 0, 0, 0, 0, 0, 0x3B]
          + [Incoming.checksum([1, 0, 0, 0, 0, 0, 0, 0x3B] as [UInt8]), 0xF7], "RQ1 checksum")
    // Settings saved by the previous version (no digital/auto-sens keys) still load.
    let old = #"{"channels":[{"sens":10,"loCut":true,"phase":false,"compOn":false,"gate":0,"threshold":30,"ratio":4,"attack":5,"release":20,"gain":50},{"sens":0,"loCut":false,"phase":false,"compOn":false,"gate":0,"threshold":30,"ratio":4,"attack":5,"release":20,"gain":50}],"link":true,"mixDb":[0,-6,0]}"#
    let s = try? JSONDecoder().decode(PanelState.self, from: Data(old.utf8))
    check(s?.channels[0].sens == 10 && s?.link == true && s?.digitalIn == true && s?.autoSensMargin == 6, "old settings")
}

func incoming() {
    // Parameter block built by hand (layout as in Incoming.blockData).
    var d = [UInt8](repeating: 0, count: 0x3B)
    d[0..<8] = [0, 1, 0, 0, 0, 0, 0, 3]          // BIOS 0x01000003
    d[8..<16] = [0, 1, 0, 2, 0, 0, 1, 0]         // MAIN 0x01020010
    d[16] = 5; d[17] = 1
    d[18] = 0                                     // digital in off
    d[19] = 0; d[20] = 6; d[21] = 2               // auto-sens manual, margin -6 dB, blinking
    d[22] = 2                                     // digital out: playback 3-4
    d[23] = 0b10; d[24] = 0b01                    // lo-cut ch2, phase ch1
    d[25] = 62; d[26] = 108                       // sens
    d[27] = 1                                     // link
    d[28] = 0b11                                  // comp on both
    d[29] = 0; d[30] = 50                         // gate
    d[31] = 3; d[32] = 25                         // attack
    d[33] = 7; d[34] = 45                         // release
    d[35] = 30; d[36] = 0                         // threshold
    d[37] = 8; d[38] = 1                          // ratio
    d[39] = 50; d[40] = 74                        // gain
    d[41..<47] = [2, 0, 0, 0, 0, 0]               // mix 0: 0 dB
    d[47..<53] = [1, 0, 0, 0, 0, 0]               // mix 1: 0x100000 = -6.02 dB
    d[53..<59] = [0, 0, 0, 0, 0, 0]               // mix 2: -inf
    let msg = Incoming.dt1([1, 0, 0, 0], d)
    check(msg.count == 72, "block message is 72 bytes")
    guard case .block(let b)? = Incoming.parse(msg) else { check(false, "block parse"); return }
    let s = b.state
    check(s.channels[0].sens == 62 && s.channels[1].sens == 108, "block sens")
    check(!s.channels[0].loCut && s.channels[1].loCut && s.channels[0].phase && !s.channels[1].phase, "block bits")
    check(s.channels[0].compOn && s.channels[1].compOn && s.link, "block comp/link")
    check(s.channels[1].gate == 50 && s.channels[1].attack == 25 && s.channels[1].release == 45, "block ch2 dynamics")
    check(s.channels[0].threshold == 30 && s.channels[0].ratio == 8 && s.channels[1].gain == 74, "block comp values")
    check(s.mixDb[0] == 0 && s.mixDb[1] == -6 && s.mixDb[2] == -.infinity, "block mix \(s.mixDb)")
    check(!s.digitalIn && !s.autoSensAuto && s.autoSensMargin == 6 && s.digitalOut == 2, "block device settings")
    check(b.autoSens == .blinking && b.info.bios == 0x0100_0003 && b.info.main == 0x0102_0010, "block info")
    check(b.info.status1 == 5 && b.info.status2 == 1, "block status bytes")
    check(DeviceInfo.versionText(0x0102_0010) == "1.02 (0010)", "version text")

    // A real block from a QUAD-CAPTURE (firmware 1.04, 2026-11-25).
    let real = "F0 41 10 00 00 56 12 01 00 00 00 00 01 00 01 00 01 02 0E 00 01 00 04 00 01 02 0E 01 00 00 00 06 00 01 01 00 48 42 00 02 32 00 19 03 2D 1E 32 1E 08 05 4A 32 01 04 0A 04 0C 07 00 00 00 0A 0A 06 00 05 0D 04 0C 09 64 F7"
        .split(separator: " ").compactMap { UInt8($0, radix: 16) }
    guard case .block(let rb)? = Incoming.parse(real) else { check(false, "real block parse"); return }
    check(DeviceInfo.versionText(rb.info.main) == "1.04 (012E)" && DeviceInfo.versionText(rb.info.bios) == "1.01 (012E)", "real versions")
    check(rb.state.channels[0].sens == 72 && rb.state.channels[1].sens == 66 && rb.state.channels[0].loCut, "real preamp")
    check(rb.state.channels[1].compOn && rb.state.channels[1].ratio == 5 && rb.state.channels[0].ratio == 8, "real comp")
    check(rb.state.mixDb == [-4, -57.5, -15] && rb.state.digitalOut == 1 && rb.state.autoSensMargin == 6, "real mix/device \(rb.state.mixDb)")

    // Apply to Device sends the whole block (TxBlk): single SetVol writes to Input 1 or 2 set
    // both on the device, a block write keeps them apart. Device-reported fields go back as read.
    var applied = rb.state
    applied.mixDb = [-4, -57.5, -15]
    let bw = applied.blockWrite(info: rb.info, autoSens: rb.autoSens)
    check(bw.address == [0x01, 0x00, 0x00, 0x00] && bw.data.count == Incoming.blockSize, "block write shape")
    guard case .block(let bb)? = Incoming.parse(ControlLink.dt1Bytes(bw)) else { check(false, "block write parse"); return }
    check(bb.state == applied && bb.info == rb.info && bb.autoSens == rb.autoSens, "block write round trip")
    check(Array(ControlLink.dt1Bytes(bw)[0..<29]) == Array(real[0..<29]), "block write keeps versions and status")

    // Round trip through the encoder used by the demo mode.
    var t = PanelState()
    t.channels[1].ratio = 3; t.mixDb = [-12, 6, -.infinity]; t.digitalOut = 1; t.link = true
    guard case .block(let b2)? = Incoming.parse(Incoming.encodeBlock(t)) else { check(false, "round trip"); return }
    check(b2.state == t, "block round trip")

    // Corrupted checksum and foreign messages are rejected.
    var bad = msg; bad[20] ^= 1
    check(Incoming.parse(bad) == nil, "bad checksum rejected")
    check(Incoming.parse([0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7]) == nil, "identity request ignored")

    // Meters: 14-bit, 16383 = 0 dBFS; GR 0x3FFF = no reduction.
    let mm = Incoming.encodeMeters([16383, 0, 8192, 1638, 16383, 16383, 0x3FFF, 8192])
    check(mm.count == 29, "meter message is 29 bytes")
    guard case .meters(let m)? = Incoming.parse(mm) else { check(false, "meter parse"); return }
    check(m.preamp[0] == 0 && m.preamp[1] == Meters.floorDb, "meter preamp")
    check(abs(m.compOut[0] + 6.02) < 0.01 && abs(m.compOut[1] + 20) < 0.01, "meter comp out")
    check(m.gainReduction[0] == 0 && abs(m.gainReduction[1] + 6.02) < 0.01, "meter GR")

    // Single-parameter DT1s from the device.
    var st = PanelState(), info = DeviceInfo(), a = AutoSensStatus.off
    func feed(_ addr: [UInt8], _ data: [UInt8]) -> Bool {
        guard case .parameter(let ad, let da)? = Incoming.parse(Incoming.dt1(addr, data)) else { return false }
        return Incoming.apply(address: ad, data: da, to: &st, info: &info, autoSens: &a)
    }
    check(feed([0, 5, 1, 4], [40]) && st.channels[1].sens == 40, "dt1 sens ch2")
    check(feed([0, 5, 0, 7], [10, 5]) && st.channels[0].gate == 10 && st.channels[0].attack == 5, "dt1 two bytes")
    check(feed([0, 5, 0, 5], [1]) && st.link, "dt1 link")
    check(feed([0, 6, 2, 8], [1, 0, 0, 0, 0, 0]) && st.mixDb[2] == -6, "dt1 mix")
    check(feed([0, 2, 1, 3], [2]) && a == .blinking, "dt1 auto-sens status")
    check(feed([0, 3, 0, 0], [1]) && st.digitalOut == 1, "dt1 digital out")
    check(feed([0, 2, 0, 1], [9]) && info.status1 == 9, "dt1 status byte")
    check(!feed([0, 0x7F, 0, 0], [1]), "dt1 unknown address")
}

/// Write what the panel would send for each case of tests/conformance/spec.json, so
/// tools/conformance/compare.py can judge it the same way as a capture of another driver.
/// Paths come from QS_SPEC and QS_GOLDEN (skipped when unset).
func conformance() {
    let env = ProcessInfo.processInfo.environment
    guard let specPath = env["QS_SPEC"], let outPath = env["QS_GOLDEN"] else { return }
    guard let data = FileManager.default.contents(atPath: specPath),
          let spec = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let cases = spec["cases"] as? [[String: Any]] else { check(false, "read \(specPath)"); return }
    let params: [String: Param] = ["locut": .loCut, "phase": .phase, "sens": .sens, "comp": .compOn,
                                   "gate": .gate, "attack": .attack, "release": .release,
                                   "threshold": .threshold, "ratio": .ratio, "gain": .gain]
    var golden: [String: Any] = [:]
    for c in cases {
        guard let id = c["id"] as? String, let a = c["action"] as? [String: Any], let op = a["op"] as? String else { continue }
        let v = a["value"] as? Int ?? 0
        var msgs: [[UInt8]]?
        switch op {
        case "set":
            if let p = params[a["param"] as? String ?? ""] {
                msgs = [dt1(p.write(channel: a["channel"] as? Int ?? 0, value: v))]
            }
        case "link": msgs = [dt1(Param.link(v == 1))]
        case "mix": msgs = [dt1(Param.mix(a["index"] as? Int ?? 0, raw: a["raw"] as? Int ?? 0))]
        case "digital_in": msgs = [dt1(Param.digitalIn(v == 1))]
        case "digital_out": msgs = [dt1(Param.digitalOut(v))]
        case "asens_mode": msgs = [dt1(Param.autoSensMode(v == 1))]
        case "asens_margin": msgs = [dt1(Param.autoSensMargin(v))]
        case "asens_button": msgs = [dt1(Param.autoSensButton)]
        case "meters": msgs = [dt1(Param.meters(v == 1))]
        case "initialize": msgs = [dt1(Param.initialize)]
        case "read": msgs = [Incoming.readRequest]
        default: msgs = nil   // sample rate: libquad's control request, not the panel encoder
        }
        golden[id] = msgs.map { $0.map { ["dir": "out", "type": "sysex", "cable": 1, "bytes": Hex.string($0)] } } ?? NSNull()
    }
    let out: [String: Any] = ["implementation": "quadsilicon-panel", "cases": golden]
    guard let json = try? JSONSerialization.data(withJSONObject: out, options: [.prettyPrinted, .sortedKeys]) else { return }
    FileManager.default.createFile(atPath: outPath, contents: json)
}
