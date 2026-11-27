// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import Foundation

// Parameter map and value tables for the QUAD-CAPTURE preamp, compressor and monitor mix.
// Ranges and display units follow the QUAD-CAPTURE owner's manual and the values the device
// reports.

enum Tables {
    static let ratio = ["1:1.0", "1:1.2", "1:1.5", "1:2.0", "1:2.8", "1:4.0", "1:8.0", "1:16", "1:∞"]
    static let ratioValue: [Double] = [1.0, 1.2, 1.5, 2.0, 2.8, 4.0, 8.0, 16.0, .infinity]
    static let attackMs: [Double] = [0.2, 0.5, 1, 2, 4, 6, 8, 10, 15, 20, 25, 30, 35, 40, 45, 50,
                                     55, 60, 65, 70, 75, 80, 85, 90, 95, 100]
    static let releaseMs: [Double] = [10, 12, 15, 18, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75,
                                      80, 85, 90, 95, 100, 110, 120, 130, 140, 150, 160, 170, 180,
                                      190, 200, 220, 240, 260, 280, 300, 320, 340, 360, 380, 400,
                                      420, 440, 460, 480, 500]

    /// Roland dB table: index 0 = -inf, index i = i - 70 dB.
    static func tableDb(_ index: Int) -> Double { index <= 0 ? -.infinity : Double(index - 70) }

    static func sensDb(_ v: Int) -> Double { Double(v) * 0.5 }                 // 0...108 -> 0...54 dB
    static func gateDb(_ v: Int) -> Double { tableDb(v) }                      // 0 = off, -69...-20 dB
    static func thresholdDb(_ v: Int) -> Double { tableDb(v + 20) }            // -50...0 dB
    static func gainDb(_ v: Int) -> Double { tableDb(v + 20) }                 // -50...+24 dB

    static func dbText(_ db: Double, plus: Bool = true) -> String {
        if db == -.infinity { return "−∞ dB" }
        let s = String(format: "%.1f dB", abs(db))
        if db < 0 { return "−" + s }
        return (plus && db > 0 ? "+" : "") + s
    }
    static func msText(_ ms: Double) -> String {
        ms < 10 ? String(format: "%.1f ms", ms) : String(format: "%.0f ms", ms)
    }

    // Monitor mix: 24-bit linear gain, 0x200000 = 0 dB, 0x7FFFFF max (about +12 dB).
    static let unity = 0x200000
    static let mixMinDb = -60.0
    static let mixMaxDb = 20 * log10(Double(0x7FFFFF) / Double(0x200000))
    static func mixRaw(_ db: Double) -> Int {
        if db <= mixMinDb { return 0 }
        return min(0x7FFFFF, Int((Double(unity) * pow(10, db / 20)).rounded()))
    }
    /// Inverse of mixRaw, rounded to the fader's 0.5 dB steps.
    static func mixDb(raw: Int) -> Double {
        guard raw > 0 else { return -.infinity }
        let db = (20 * log10(Double(raw) / Double(unity)) * 2).rounded() / 2
        return db < mixMinDb ? -.infinity : min(mixMaxDb, db)
    }
}

/// One controllable device parameter: a DT1 address and its encoded data bytes.
struct DeviceWrite: Hashable {
    var address: [UInt8]   // 4 bytes
    var data: [UInt8]
}

enum Param {
    /// Preamp/compressor parameter on channel ch (0 or 1): DT1 00 05 ch a3.
    case loCut, phase, sens, compOn, gate, attack, release, threshold, ratio, gain

    var a3: UInt8 {
        switch self {
        case .loCut: 0x01
        case .phase: 0x02
        case .sens: 0x04
        case .compOn: 0x06
        case .gate: 0x07
        case .attack: 0x08
        case .release: 0x09
        case .threshold: 0x0A
        case .ratio: 0x0B
        case .gain: 0x0C
        }
    }

    func write(channel: Int, value: Int) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x05, UInt8(channel), a3], data: [UInt8(clamping: value)])
    }

    static func link(_ on: Bool) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x05, 0x00, 0x05], data: [on ? 1 : 0])
    }

    /// Coaxial digital input: 1 = auto, 0 = off.
    static func digitalIn(_ auto: Bool) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x02, 0x00, 0x04], data: [auto ? 1 : 0])
    }
    /// Coaxial digital output source: 0 = direct mix, 1 = playback 1-2, 2 = playback 3-4.
    static func digitalOut(_ source: Int) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x03, 0x00, 0x00], data: [UInt8(clamping: min(2, max(0, source)))])
    }
    /// Auto-sens mode: 1 = auto, 0 = manual.
    static func autoSensMode(_ auto: Bool) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x02, 0x01, 0x00], data: [auto ? 1 : 0])
    }
    /// Auto-sens margin 0...12 (0 ... -12 dB).
    static func autoSensMargin(_ v: Int) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x02, 0x01, 0x01], data: [UInt8(clamping: min(12, max(0, v)))])
    }
    /// The Auto-Sens button (always 1); the device reports progress on 00 02 01 03.
    static let autoSensButton = DeviceWrite(address: [0x00, 0x02, 0x01, 0x02], data: [1])
    /// Level-meter reporting on or off.
    static func meters(_ on: Bool) -> DeviceWrite {
        DeviceWrite(address: [0x00, 0x0A, 0x00, 0x00], data: [on ? 1 : 0])
    }
    /// Reset the device's settings to factory defaults (Roland menu "Initialize…").
    static let initialize = DeviceWrite(address: [0x00, 0x00, 0x00, 0x02], data: [0])

    /// Monitor mix level idx 0...2: DT1 00 06 0i 08, six data bytes, one nibble each, high first.
    static func mix(_ idx: Int, db: Double) -> DeviceWrite { mix(idx, raw: Tables.mixRaw(db)) }

    static func mix(_ idx: Int, raw: Int) -> DeviceWrite {
        let v = min(0x7FFFFF, max(0, raw))
        let nibbles = (0..<6).map { UInt8((v >> (20 - 4 * $0)) & 0xF) }
        return DeviceWrite(address: [0x00, 0x06, UInt8(idx), 0x08], data: nibbles)
    }
}

struct ChannelState: Codable, Equatable {
    var sens = 0            // 0...108
    var loCut = false
    var phase = false
    var compOn = false
    var gate = 0            // 0...50
    var threshold = 30      // 0...50 (-20 dB)
    var ratio = 4           // 0...8 (1:2.8)
    var attack = 5          // 0...25 (6 ms)
    var release = 20        // 0...45 (100 ms)
    var gain = 50           // 0...74 (0 dB)

    func writes(channel ch: Int) -> [DeviceWrite] {
        [
            Param.sens.write(channel: ch, value: sens),
            Param.loCut.write(channel: ch, value: loCut ? 1 : 0),
            Param.phase.write(channel: ch, value: phase ? 1 : 0),
            Param.compOn.write(channel: ch, value: compOn ? 1 : 0),
            Param.gate.write(channel: ch, value: gate),
            Param.threshold.write(channel: ch, value: threshold),
            Param.ratio.write(channel: ch, value: ratio),
            Param.attack.write(channel: ch, value: attack),
            Param.release.write(channel: ch, value: release),
            Param.gain.write(channel: ch, value: gain),
        ]
    }
}

struct PanelState: Codable, Equatable {
    var channels = [ChannelState(), ChannelState()]
    var link = false
    var mixDb: [Double] = [0, 0, 0]   // Input 1, Input 2, Coax 3/4
    var digitalIn = true              // coax input: auto (true) or off
    var digitalOut = 0                // 0 direct mix, 1 playback 1-2, 2 playback 3-4
    var autoSensAuto = true           // auto-sens mode: auto (true) or manual
    var autoSensMargin = 6            // 0...12 -> 0 ... -12 dB; factory default -6 dB

    init() {}

    // Settings saved by older versions lack the newer keys; keep their defaults.
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let d = PanelState()
        channels = try c.decodeIfPresent([ChannelState].self, forKey: .channels) ?? d.channels
        link = try c.decodeIfPresent(Bool.self, forKey: .link) ?? d.link
        mixDb = try c.decodeIfPresent([Double].self, forKey: .mixDb) ?? d.mixDb
        digitalIn = try c.decodeIfPresent(Bool.self, forKey: .digitalIn) ?? d.digitalIn
        digitalOut = try c.decodeIfPresent(Int.self, forKey: .digitalOut) ?? d.digitalOut
        autoSensAuto = try c.decodeIfPresent(Bool.self, forKey: .autoSensAuto) ?? d.autoSensAuto
        autoSensMargin = try c.decodeIfPresent(Int.self, forKey: .autoSensMargin) ?? d.autoSensMargin
        if channels.count != 2 { channels = d.channels }
        if mixDb.count != 3 { mixDb = d.mixDb }
    }

    var allWrites: [DeviceWrite] {
        [Param.link(link)]
            + channels[0].writes(channel: 0) + channels[1].writes(channel: 1)
            + (0..<3).map { Param.mix($0, db: mixDb[$0]) }
            + [Param.digitalIn(digitalIn), Param.digitalOut(digitalOut),
               Param.autoSensMode(autoSensAuto), Param.autoSensMargin(autoSensMargin)]
    }

    /// Every setting in one DT1 to 01 00 00 00 (the full parameter block). The only way to give Input 1 and 2 different monitor levels: the
    /// device copies a single 00 06 00 08 / 00 06 01 08 write to the other input. Version and
    /// status fields are not panel settings; pass back what the device last reported.
    func blockWrite(info: DeviceInfo, autoSens: AutoSensStatus) -> DeviceWrite {
        DeviceWrite(address: Incoming.blockAddress, data: Incoming.blockData(self, info: info, autoSens: autoSens))
    }
}

enum Hex {
    static func string(_ b: [UInt8]) -> String { b.map { String(format: "%02X", $0) }.joined(separator: " ") }
}
