// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import Foundation

// Parsing of the SysEx messages the QUAD-CAPTURE sends on the control cable. All of them are
// Roland-format DT1 SysEx (F0 41 10 00 00 56 12 a0 a1 a2 a3 data… sum F7).

/// Read-only facts the device reports about itself.
struct DeviceInfo: Equatable {
    var bios: UInt32 = 0
    var main: UInt32 = 0
    var status1: UInt8 = 0   // 00 02 00 01, meaning unknown
    var status2: UInt8 = 0   // 00 02 00 02, meaning unknown

    /// Roland shows versions as "%d.%02d (%04X)"; the split of the 32-bit value into those
    /// three fields is a guess.
    static func versionText(_ v: UInt32) -> String {
        String(format: "%d.%02d (%04X)", (v >> 24) & 0xFF, (v >> 16) & 0xFF, v & 0xFFFF)
    }
}

/// Auto-sens progress reported on 00 02 01 03.
enum AutoSensStatus: Int {
    case off = 0, on = 1, blinking = 2
}

/// The 8 level-meter values, in dBFS (or dB of gain reduction, <= 0).
struct Meters: Equatable {
    static let floorDb = -96.0
    var preamp = [floorDb, floorDb]
    var compOut = [floorDb, floorDb]
    var mixOut = [floorDb, floorDb]   // L, R
    var gainReduction = [0.0, 0.0]

    static func db(_ v: Int) -> Double {
        v <= 0 ? floorDb : max(floorDb, 20 * log10(Double(v) / 16383))
    }
}

/// Full parameter block: reply to RQ1 01 00 00 00 (size 0x3B).
struct ParameterBlock: Equatable {
    var state: PanelState
    var info: DeviceInfo
    var autoSens: AutoSensStatus
}

enum DeviceMessage: Equatable {
    case block(ParameterBlock)
    /// Single-parameter DT1 (one address, one or more data bytes).
    case parameter(address: [UInt8], data: [UInt8])
    case meters(Meters)
}

enum Incoming {
    static let header: [UInt8] = [0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x12]
    static let blockSize = 0x3B
    /// RQ1 01 00 00 00, size 0x3B: ask for the full parameter block.
    static let readRequest: [UInt8] = [0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x11, 0x01, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x3B, 0x44, 0xF7]

    /// Parse a complete SysEx message; nil if it is not a valid QUAD-CAPTURE DT1.
    static func parse(_ m: [UInt8]) -> DeviceMessage? {
        guard m.count >= 14, Array(m[0..<7]) == header, m.last == 0xF7 else { return nil }
        let body = m[7..<(m.count - 2)]
        guard body.allSatisfy({ $0 < 0x80 }), m[m.count - 2] == checksum(body) else { return nil }
        let addr = Array(m[7..<11])
        let data = Array(m[11..<(m.count - 2)])
        if addr == [0x01, 0x00, 0x00, 0x00] {
            return data.count >= blockSize ? .block(block(data)) : nil
        }
        if addr == [0x00, 0x0A, 0x00, 0x01] {
            return data.count >= 16 ? .meters(meters(data)) : nil
        }
        return .parameter(address: addr, data: data)
    }

    static func checksum<C: Collection>(_ bytes: C) -> UInt8 where C.Element == UInt8 {
        let sum = bytes.reduce(0) { $0 + Int($1) }
        return UInt8((128 - sum % 128) % 128)
    }

    private static func nibbles(_ d: [UInt8], _ at: Int, _ n: Int) -> UInt32 {
        (0..<n).reduce(0) { ($0 << 4) | UInt32(d[at + $1] & 0x0F) }
    }

    private static func clamp(_ v: UInt8, _ hi: Int) -> Int { min(hi, Int(v)) }

    static func block(_ d: [UInt8]) -> ParameterBlock {
        var s = PanelState()
        for c in 0..<2 {
            var ch = ChannelState()
            ch.loCut = d[23] >> c & 1 == 1
            ch.phase = d[24] >> c & 1 == 1
            ch.sens = clamp(d[25 + c], 108)
            ch.compOn = d[28] >> c & 1 == 1
            ch.gate = clamp(d[29 + c], 50)
            ch.attack = clamp(d[31 + c], 25)
            ch.release = clamp(d[33 + c], 45)
            ch.threshold = clamp(d[35 + c], 50)
            ch.ratio = clamp(d[37 + c], 8)
            ch.gain = clamp(d[39 + c], 74)
            s.channels[c] = ch
        }
        s.link = d[27] & 1 == 1
        s.mixDb = (0..<3).map { Tables.mixDb(raw: Int(nibbles(d, 41 + 6 * $0, 6))) }
        s.digitalIn = d[18] & 1 == 1
        s.autoSensAuto = d[19] & 1 == 1
        s.autoSensMargin = clamp(d[20], 12)
        s.digitalOut = clamp(d[22], 2)
        let info = DeviceInfo(bios: nibbles(d, 0, 8), main: nibbles(d, 8, 8), status1: d[16], status2: d[17])
        return ParameterBlock(state: s, info: info, autoSens: AutoSensStatus(rawValue: Int(d[21])) ?? .off)
    }

    static func meters(_ d: [UInt8]) -> Meters {
        let v = (0..<8).map { Int(d[2 * $0] & 0x7F) << 7 | Int(d[2 * $0 + 1] & 0x7F) }
        var m = Meters()
        m.preamp = [Meters.db(v[0]), Meters.db(v[1])]
        m.compOut = [Meters.db(v[2]), Meters.db(v[3])]
        m.mixOut = [Meters.db(v[4]), Meters.db(v[5])]
        m.gainReduction = [min(0, Meters.db(v[6])), min(0, Meters.db(v[7]))]
        return m
    }

    /// Apply a single-parameter DT1 from the device. Returns false if the address is not one
    /// the panel shows. Consecutive data bytes go to consecutive addresses, except the 6-byte
    /// monitor levels.
    @discardableResult
    static func apply(address a: [UInt8], data: [UInt8], to s: inout PanelState,
                      info: inout DeviceInfo, autoSens: inout AutoSensStatus) -> Bool {
        guard a.count == 4, !data.isEmpty else { return false }
        if a[0] == 0x00, a[1] == 0x06, a[2] <= 2, a[3] == 0x08, data.count >= 6 {
            s.mixDb[Int(a[2])] = Tables.mixDb(raw: Int(nibbles(data, 0, 6)))
            return true
        }
        var any = false
        for (i, v) in data.enumerated() {
            let a3 = Int(a[3]) + i
            any = applyOne(a[0], a[1], a[2], a3, v, &s, &info, &autoSens) || any
        }
        return any
    }

    private static func applyOne(_ a0: UInt8, _ a1: UInt8, _ a2: UInt8, _ a3: Int, _ v: UInt8,
                                 _ s: inout PanelState, _ info: inout DeviceInfo,
                                 _ autoSens: inout AutoSensStatus) -> Bool {
        guard a0 == 0 else { return false }
        switch (a1, a2) {
        case (0x05, 0...1):
            let c = Int(a2)
            switch a3 {
            case 0x01: s.channels[c].loCut = v & 1 == 1
            case 0x02: s.channels[c].phase = v & 1 == 1
            case 0x04: s.channels[c].sens = clamp(v, 108)
            case 0x05 where c == 0: s.link = v & 1 == 1
            case 0x06: s.channels[c].compOn = v & 1 == 1
            case 0x07: s.channels[c].gate = clamp(v, 50)
            case 0x08: s.channels[c].attack = clamp(v, 25)
            case 0x09: s.channels[c].release = clamp(v, 45)
            case 0x0A: s.channels[c].threshold = clamp(v, 50)
            case 0x0B: s.channels[c].ratio = clamp(v, 8)
            case 0x0C: s.channels[c].gain = clamp(v, 74)
            default: return false
            }
        case (0x02, 0x00):
            switch a3 {
            case 0x01: info.status1 = v
            case 0x02: info.status2 = v
            case 0x04: s.digitalIn = v & 1 == 1
            default: return false
            }
        case (0x02, 0x01):
            switch a3 {
            case 0x00: s.autoSensAuto = v & 1 == 1
            case 0x01: s.autoSensMargin = clamp(v, 12)
            case 0x03: autoSens = AutoSensStatus(rawValue: Int(v)) ?? .off
            default: return false
            }
        case (0x03, 0x00) where a3 == 0x00:
            s.digitalOut = clamp(v, 2)
        default:
            return false
        }
        return true
    }

    /// The bytes the device would send for a block (for tests and the demo mode).
    static func encodeBlock(_ s: PanelState, info: DeviceInfo = DeviceInfo(),
                            autoSens: AutoSensStatus = .off) -> [UInt8] {
        dt1(blockAddress, blockData(s, info: info, autoSens: autoSens))
    }

    static let blockAddress: [UInt8] = [0x01, 0x00, 0x00, 0x00]

    /// The block's data bytes, laid out as in the RQ1 reply.
    static func blockData(_ s: PanelState, info: DeviceInfo, autoSens: AutoSensStatus) -> [UInt8] {
        var d = [UInt8](repeating: 0, count: blockSize)
        for i in 0..<8 { d[i] = UInt8(info.bios >> (28 - 4 * UInt32(i)) & 0xF) }
        for i in 0..<8 { d[8 + i] = UInt8(info.main >> (28 - 4 * UInt32(i)) & 0xF) }
        d[16] = info.status1; d[17] = info.status2
        d[18] = s.digitalIn ? 1 : 0
        d[19] = s.autoSensAuto ? 1 : 0
        d[20] = UInt8(s.autoSensMargin)
        d[21] = UInt8(autoSens.rawValue)
        d[22] = UInt8(s.digitalOut)
        for c in 0..<2 {
            let ch = s.channels[c]
            d[23] |= (ch.loCut ? 1 : 0) << c
            d[24] |= (ch.phase ? 1 : 0) << c
            d[25 + c] = UInt8(ch.sens)
            d[28] |= (ch.compOn ? 1 : 0) << c
            d[29 + c] = UInt8(ch.gate)
            d[31 + c] = UInt8(ch.attack)
            d[33 + c] = UInt8(ch.release)
            d[35 + c] = UInt8(ch.threshold)
            d[37 + c] = UInt8(ch.ratio)
            d[39 + c] = UInt8(ch.gain)
        }
        d[27] = s.link ? 1 : 0
        for i in 0..<3 { d.replaceSubrange((41 + 6 * i)..<(47 + 6 * i), with: Param.mix(i, db: s.mixDb[i]).data) }
        return d
    }

    static func encodeMeters(_ raw: [Int]) -> [UInt8] {
        dt1([0x00, 0x0A, 0x00, 0x01], raw.flatMap { [UInt8($0 >> 7 & 0x7F), UInt8($0 & 0x7F)] })
    }

    static func dt1(_ addr: [UInt8], _ data: [UInt8]) -> [UInt8] {
        header + addr + data + [checksum(addr + data), 0xF7]
    }
}
