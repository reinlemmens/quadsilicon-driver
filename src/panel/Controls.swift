// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import SwiftUI

/// Rotary control over an integer range. Drag vertically (hold Option for fine steps),
/// double-click to reset; VoiceOver can adjust it with increment/decrement.
struct Knob: View {
    let title: String
    @Binding var value: Int
    let range: ClosedRange<Int>
    let defaultValue: Int
    var size: CGFloat = 44
    let format: (Int) -> String
    var onChange: (Int) -> Void = { _ in }

    @State private var dragStart: Int?
    @Environment(\.isEnabled) private var isEnabled

    private var fraction: Double {
        Double(value - range.lowerBound) / Double(max(1, range.upperBound - range.lowerBound))
    }

    var body: some View {
        VStack(spacing: 4) {
            ZStack {
                Circle()
                    .fill(.background.secondary)
                    .shadow(color: .black.opacity(0.18), radius: 1.5, y: 1)
                Arc(from: 0, to: 1)
                    .stroke(.quaternary, style: StrokeStyle(lineWidth: 3.5, lineCap: .round))
                    .padding(-5)
                Arc(from: 0, to: fraction)
                    .stroke(isEnabled ? Color.accentColor : .secondary,
                            style: StrokeStyle(lineWidth: 3.5, lineCap: .round))
                    .padding(-5)
                Capsule()
                    .fill(.primary.opacity(0.75))
                    .frame(width: 2.5, height: size * 0.28)
                    .offset(y: -size * 0.24)
                    .rotationEffect(.degrees(-135 + 270 * fraction))
            }
            .frame(width: size, height: size)
            .padding(5)
            .contentShape(Rectangle())
            .gesture(drag)
            .onTapGesture(count: 2) { set(defaultValue) }
            Text(format(value))
                .font(.system(size: 11, weight: .medium).monospacedDigit())
                .foregroundStyle(.primary)
            Text(title)
                .font(.system(size: 10, weight: .medium))
                .foregroundStyle(.secondary)
                .textCase(.uppercase)
        }
        .opacity(isEnabled ? 1 : 0.45)
        .accessibilityElement()
        .accessibilityLabel(title)
        .accessibilityValue(format(value))
        .accessibilityAdjustableAction { dir in
            switch dir {
            case .increment: set(value + 1)
            case .decrement: set(value - 1)
            @unknown default: break
            }
        }
        .help("\(title): \(format(value)). Drag up or down, Option-drag for fine steps, double-click to reset.")
    }

    private var drag: some Gesture {
        DragGesture(minimumDistance: 1)
            .onChanged { g in
                if dragStart == nil { dragStart = value }
                let fine = NSEvent.modifierFlags.contains(.option)
                let span = Double(range.upperBound - range.lowerBound)
                let pointsForFullRange = fine ? 800.0 : 180.0
                let delta = -g.translation.height / pointsForFullRange * span
                set(dragStart! + Int(delta.rounded()))
            }
            .onEnded { _ in dragStart = nil }
    }

    private func set(_ v: Int) {
        let c = min(range.upperBound, max(range.lowerBound, v))
        guard c != value else { return }
        value = c
        onChange(c)
    }
}

/// 270-degree arc used by Knob, from 7:30 to 4:30 o'clock.
struct Arc: Shape {
    var from: Double
    var to: Double
    func path(in r: CGRect) -> Path {
        var p = Path()
        p.addArc(center: CGPoint(x: r.midX, y: r.midY), radius: min(r.width, r.height) / 2,
                 startAngle: .degrees(135 + 270 * from), endAngle: .degrees(135 + 270 * to), clockwise: false)
        return p
    }
}

/// Vertical fader in dB, bottom = -inf. Double-click resets to 0 dB.
struct Fader: View {
    let title: String
    @Binding var db: Double
    var onChange: (Double) -> Void = { _ in }

    private let minDb = Tables.mixMinDb
    private let maxDb = Tables.mixMaxDb
    private let trackHeight: CGFloat = 190

    private func position(_ db: Double) -> Double {
        db <= minDb ? 0 : 0.03 + 0.97 * (db - minDb) / (maxDb - minDb)
    }
    private func db(at p: Double) -> Double {
        p < 0.03 ? -.infinity : minDb + (p - 0.03) / 0.97 * (maxDb - minDb)
    }

    var body: some View {
        VStack(spacing: 8) {
            Text(Tables.dbText(db))
                .font(.system(size: 11, weight: .medium).monospacedDigit())
            GeometryReader { geo in
                let h = geo.size.height
                let p = position(db)
                ZStack(alignment: .bottom) {
                    Capsule().fill(.quaternary).frame(width: 6)
                    Capsule().fill(Color.accentColor).frame(width: 6, height: max(6, h * p))
                    // 0 dB tick
                    Rectangle().fill(.secondary).frame(width: 22, height: 1)
                        .offset(y: -h * position(0))
                    RoundedRectangle(cornerRadius: 5)
                        .fill(.background)
                        .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(.separator))
                        .overlay(Rectangle().fill(.primary.opacity(0.6)).frame(height: 1.5).padding(.horizontal, 5))
                        .shadow(color: .black.opacity(0.2), radius: 1.5, y: 1)
                        .frame(width: 34, height: 18)
                        .offset(y: -h * p + 9)
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
                .contentShape(Rectangle())
                .gesture(DragGesture(minimumDistance: 0).onChanged { g in
                    let np = min(1, max(0, 1 - g.location.y / h))
                    set(db(at: np))
                })
                .onTapGesture(count: 2) { set(0) }
            }
            .frame(width: 44, height: trackHeight)
            Text(title)
                .font(.system(size: 10, weight: .medium))
                .foregroundStyle(.secondary)
                .textCase(.uppercase)
                .fixedSize()
        }
        .accessibilityElement()
        .accessibilityLabel(title)
        .accessibilityValue(Tables.dbText(db))
        .accessibilityAdjustableAction { dir in
            let step = 1.0
            let base = db == -.infinity ? minDb - step : db
            switch dir {
            case .increment: set(min(maxDb, base + step))
            case .decrement: set(base - step < minDb ? -.infinity : base - step)
            @unknown default: break
            }
        }
        .help("\(title): drag to set, double-click for 0 dB")
    }

    private func set(_ v: Double) {
        let r = v == -.infinity ? v : (v * 2).rounded() / 2   // 0.5 dB steps
        guard r != db else { return }
        db = r
        onChange(r)
    }
}

/// Static transfer curve of gate + compressor + make-up gain (input dB vs output dB).
struct CompressorCurve: View {
    let channel: ChannelState
    /// Current preamp level, drawn as a dot on the curve (nil: no meters).
    var inputDb: Double? = nil
    private let lo = -60.0, hi = 0.0

    var body: some View {
        Canvas { ctx, size in
            func pt(_ i: Double, _ o: Double) -> CGPoint {
                CGPoint(x: (i - lo) / (hi - lo) * size.width,
                        y: size.height - (min(hi, max(lo, o)) - lo) / (hi - lo) * size.height)
            }
            // grid every 12 dB
            var grid = Path()
            for d in stride(from: lo, through: hi, by: 12) {
                grid.move(to: pt(d, lo)); grid.addLine(to: pt(d, hi))
                grid.move(to: pt(lo, d)); grid.addLine(to: pt(hi, d))
            }
            ctx.stroke(grid, with: .style(.quaternary), lineWidth: 0.5)
            var unity = Path()
            unity.move(to: pt(lo, lo)); unity.addLine(to: pt(hi, hi))
            ctx.stroke(unity, with: .style(.tertiary), style: StrokeStyle(lineWidth: 1, dash: [3, 3]))

            let on = channel.compOn
            let gate = Tables.gateDb(channel.gate)
            let thr = Tables.thresholdDb(channel.threshold)
            let ratio = Tables.ratioValue[channel.ratio]
            let makeup = Tables.gainDb(channel.gain)
            func out(_ i: Double) -> Double {
                guard on else { return i }
                if i < gate { return -200 }
                let c = i <= thr ? i : thr + (i - thr) / ratio
                return c + makeup
            }
            var curve = Path()
            var first = true
            for step in 0...240 {
                let i = lo + (hi - lo) * Double(step) / 240
                let p = pt(i, out(i))
                if first { curve.move(to: p); first = false } else { curve.addLine(to: p) }
            }
            ctx.stroke(curve, with: .color(on ? .accentColor : .secondary), style: StrokeStyle(lineWidth: 2, lineJoin: .round))
            if on && thr > lo {
                let p = pt(thr, out(thr))
                ctx.fill(Path(ellipseIn: CGRect(x: p.x - 3, y: p.y - 3, width: 6, height: 6)), with: .color(.accentColor))
            }
            if let i = inputDb, i > lo {
                let p = pt(min(hi, i), out(min(hi, i)))
                ctx.fill(Path(ellipseIn: CGRect(x: p.x - 4, y: p.y - 4, width: 8, height: 8)), with: .color(.primary.opacity(0.8)))
            }
        }
        .background(.background.secondary, in: RoundedRectangle(cornerRadius: 8))
        .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(.separator.opacity(0.6)))
        .accessibilityLabel("Compressor transfer curve")
    }
}

/// Vertical level meter in dBFS with a latched clip light. With gainReduction it shows
/// 0 ... -20 dB of gain reduction filling from the top instead.
struct LevelMeter: View {
    let db: Double
    var clipAt: Double? = nil
    var gainReduction = false
    var length: CGFloat = 80
    var thickness: CGFloat = 6

    @State private var clipped = false
    @State private var clipTask: Task<Void, Never>?

    private let floor = -60.0
    private var fraction: Double {
        gainReduction ? min(1, max(0, -db / 20)) : min(1, max(0, (db - floor) / -floor))
    }

    var body: some View {
        VStack(spacing: 3) {
            Circle()
                .fill(clipped ? Color.red : Color.secondary.opacity(0.25))
                .frame(width: thickness, height: thickness)
                .opacity(clipAt == nil ? 0 : 1)
            ZStack(alignment: gainReduction ? .top : .bottom) {
                Capsule().fill(.quaternary)
                Group {
                    if gainReduction {
                        Rectangle().fill(.orange)
                    } else {
                        LinearGradient(stops: [
                            .init(color: .green, location: 0),
                            .init(color: .green, location: 0.72),
                            .init(color: .yellow, location: 0.84),
                            .init(color: .red, location: 1),
                        ], startPoint: .bottom, endPoint: .top)
                    }
                }
                .frame(height: length)
                .mask(alignment: gainReduction ? .top : .bottom) {
                    Rectangle().frame(height: length * fraction)
                }
            }
            .frame(width: thickness, height: length)
            .clipShape(Capsule())
            .animation(.linear(duration: 0.08), value: fraction)
        }
        .onChange(of: db) {
            guard let clipAt, db >= clipAt else { return }
            clipped = true
            clipTask?.cancel()
            clipTask = Task { @MainActor in
                try? await Task.sleep(for: .seconds(1.5))
                if !Task.isCancelled { clipped = false }
            }
        }
        .accessibilityElement()
        .accessibilityLabel(gainReduction ? "Gain reduction" : "Level")
        .accessibilityValue(gainReduction ? Tables.dbText(-db) : (db <= Meters.floorDb ? "silent" : Tables.dbText(db)))
    }
}

/// One or two meters with a caption underneath.
struct MeterGroup: View {
    let title: String
    let values: [Double]
    var clipAt: Double? = nil
    var gainReduction = false
    var length: CGFloat = 80

    var body: some View {
        VStack(spacing: 4) {
            HStack(spacing: 3) {
                ForEach(values.indices, id: \.self) { i in
                    LevelMeter(db: values[i], clipAt: clipAt, gainReduction: gainReduction, length: length)
                }
            }
            Text(title)
                .font(.system(size: 9, weight: .medium))
                .foregroundStyle(.secondary)
                .textCase(.uppercase)
                .fixedSize()
        }
        .help(help)
    }

    private var help: String {
        let v = values.map { gainReduction ? Tables.dbText(-$0) : ($0 <= Meters.floorDb ? "−∞" : String(format: "%.1f", $0)) }
        return "\(title): " + v.joined(separator: " / ") + (gainReduction ? " reduction" : " dBFS")
    }
}

/// Small on/off button that is clearly filled with the accent color when on.
struct PillToggleStyle: ToggleStyle {
    @Environment(\.isEnabled) private var isEnabled

    func makeBody(configuration: Configuration) -> some View {
        Button { configuration.isOn.toggle() } label: {
            configuration.label
                .font(.system(size: 11, weight: .medium))
                .foregroundStyle(configuration.isOn ? Color.white : Color.primary)
                .padding(.horizontal, 10)
                .padding(.vertical, 4)
                .frame(minWidth: 64)
                .background(configuration.isOn ? AnyShapeStyle(Color.accentColor) : AnyShapeStyle(.quaternary),
                            in: RoundedRectangle(cornerRadius: 6))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .opacity(isEnabled ? 1 : 0.45)
        .accessibilityAddTraits(configuration.isOn ? .isSelected : [])
    }
}
