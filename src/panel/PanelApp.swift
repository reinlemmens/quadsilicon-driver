// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import SwiftUI

@main
struct QuadSiliconPanelApp: App {
    @State private var model = DeviceModel()

    var body: some Scene {
        Window("QuadSilicon", id: "main") {
            ContentView()
                .environment(model)

        }
        .windowToolbarStyle(.unified)
        .commands {
            CommandGroup(replacing: .appInfo) {
                AboutMenuItem()
            }
            CommandGroup(after: .newItem) {
                Button("Read Settings from Device") { model.readDevice() }
                    .keyboardShortcut("r")
                    .disabled(!model.isConnected)
                Button("Apply Settings to Device") { model.applyAll() }
                    .keyboardShortcut("s", modifiers: [.command, .shift])
                    .disabled(!model.isConnected)
            }
        }

        Settings {
            SettingsView().environment(model)
        }

        Window("About QuadSilicon", id: "about") {
            AboutView()
        }
        .windowResizability(.contentSize)
        .windowStyle(.hiddenTitleBar)
    }
}

struct AboutMenuItem: View {
    @Environment(\.openWindow) private var openWindow
    var body: some View {
        Button("About QuadSilicon") { openWindow(id: "about") }
    }
}

struct ContentView: View {
    @Environment(DeviceModel.self) private var model
    @State private var showLog = false
    @Environment(\.openWindow) private var openWindow
    @Environment(\.openSettings) private var openSettings

    var body: some View {
        VStack(spacing: 0) {
            if model.isConnected && (model.sync == .reading || model.sync == .unreadable) {
                SyncBanner()
            }
            if let err = model.lastError {
                ErrorBanner(text: err) { model.lastError = nil }
            }
            HStack(alignment: .top, spacing: 14) {
                ChannelStrip(channel: 0)
                LinkToggle()
                ChannelStrip(channel: 1)
                MixerCard()
            }
            .padding(18)
            .disabled(!model.isConnected)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
            HStack {
                Spacer()
                SweeleBadge()
            }
            .padding(.horizontal, 18)
            .padding(.bottom, 10)
        }
        .frame(minWidth: 990, minHeight: 640)
        .background(.windowBackground)
        .toolbar {
            ToolbarItem(placement: .navigation) { ConnectionPill() }
            ToolbarItem(placement: .principal) { RatePicker() }
            ToolbarItemGroup(placement: .primaryAction) {
                AutoSensButton()
                Button { model.applyAll() } label: {
                    Label("Apply to Device", systemImage: "arrow.up.circle")
                }
                .help("Send every setting shown here to the QUAD-CAPTURE")
                .disabled(!model.isConnected)
                Button { showLog.toggle() } label: {
                    Label("Messages", systemImage: "list.bullet.rectangle")
                }
                .help("Show the SysEx messages exchanged with the device")
            }
        }
        .inspector(isPresented: $showLog) {
            MessageLog().inspectorColumnWidth(min: 280, ideal: 340, max: 520)
        }
        .task { await Snapshot.runIfRequested(showLog: $showLog, openWindow: openWindow, openSettings: openSettings) }
    }
}

/// Debug aid: QS_SNAPSHOT=/path/out.png renders the window (including its toolbar) to a PNG
/// after 2 s, and QS_SNAPSHOT_LOG=1 opens the message log first; QS_SNAPSHOT_ABOUT=1 or
/// QS_SNAPSHOT_SETTINGS=1 renders that window instead. The app keeps running.
enum Snapshot {
    @MainActor static func runIfRequested(showLog: Binding<Bool>, openWindow: OpenWindowAction,
                                          openSettings: OpenSettingsAction) async {
        let env = ProcessInfo.processInfo.environment
        guard let path = env["QS_SNAPSHOT"] else { return }
        if env["QS_SNAPSHOT_LOG"] != nil { showLog.wrappedValue = true }
        if env["QS_SNAPSHOT_DARK"] != nil { NSApp.appearance = NSAppearance(named: .darkAqua) }
        if env["QS_SNAPSHOT_ABOUT"] != nil { openWindow(id: "about") }
        if env["QS_SNAPSHOT_SETTINGS"] != nil { openSettings() }
        try? await Task.sleep(for: .seconds(2))
        let other = env["QS_SNAPSHOT_ABOUT"] != nil || env["QS_SNAPSHOT_SETTINGS"] != nil
        guard let window = NSApp.windows.first(where: { $0.isVisible && ($0.title != "QuadSilicon") == other }),
              let frameView = window.contentView?.superview else { return }
        let rect = frameView.bounds
        // Prefer a real window capture (own windows need no Screen Recording permission);
        // cacheDisplay leaves scroll views such as grouped Forms blank. The API is obsolete
        // in the current SDK, so look it up at run time.
        typealias Capture = @convention(c) (CGRect, UInt32, UInt32, UInt32) -> Unmanaged<CGImage>?
        if let sym = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "CGWindowListCreateImage"),
           let cg = unsafeBitCast(sym, to: Capture.self)(.null, 1 << 3 /* including window */,
                                                         UInt32(window.windowNumber), 1 << 0 /* ignore framing */)?
               .takeRetainedValue(),
           let png = NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:]) {
            try? png.write(to: URL(fileURLWithPath: path))
            return
        }
        guard let snap = frameView.bitmapImageRepForCachingDisplay(in: rect) else { return }
        frameView.cacheDisplay(in: rect, to: snap)
        // Composite onto the window background so dark-mode text is visible in the PNG.
        let img = NSImage(size: rect.size)
        img.lockFocus()
        window.backgroundColor.setFill()
        rect.fill()
        snap.draw(in: rect)
        img.unlockFocus()
        guard let tiff = img.tiffRepresentation, let rep = NSBitmapImageRep(data: tiff) else { return }
        try? rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: path))
    }
}

// MARK: - Toolbar

struct ConnectionPill: View {
    @Environment(DeviceModel.self) private var model

    var body: some View {
        HStack(spacing: 6) {
            Circle().fill(color).frame(width: 8, height: 8)
            Text(text).font(.callout)
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 4)
        .background(.quaternary.opacity(0.6), in: Capsule())
        .help(help)
    }

    private var color: Color {
        switch model.connection {
        case .daemon, .direct: .green
        case .demo: .orange
        case .searching: .yellow
        case .unavailable: .red
        }
    }
    private var text: String {
        switch model.connection {
        case .daemon, .direct: "QUAD-CAPTURE"
        case .demo: "Demo"
        case .searching: "Searching…"
        case .unavailable: "Not Connected"
        }
    }
    private var help: String {
        switch model.connection {
        case .daemon: "Connected through the QuadSilicon audio service"
        case .direct: "Connected directly over USB (audio service not running)"
        case .demo: "Demo mode (QS_DEMO): no device, simulated settings and meters"
        case .searching: "Looking for the device"
        case .unavailable(let why): why
        }
    }
}

struct RatePicker: View {
    @Environment(DeviceModel.self) private var model

    var body: some View {
        HStack(spacing: 8) {
            Picker("Sample Rate", selection: Binding(
                get: { model.rate ?? 0 },
                set: { model.setRate($0) })) {
                ForEach(DeviceModel.rates, id: \.self) { r in
                    Text(r % 1000 == 0 ? "\(r / 1000) kHz" : String(format: "%.1f kHz", Double(r) / 1000)).tag(r)
                }
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .fixedSize()
            .disabled(!model.isConnected || model.changingRate)
            .help("Device sample rate. 192 kHz has 2 inputs and 2 outputs.")
            if model.changingRate { ProgressView().controlSize(.small) }
        }
    }
}

// MARK: - Banners

struct SyncBanner: View {
    @Environment(DeviceModel.self) private var model
    var body: some View {
        HStack(spacing: 10) {
            if model.sync == .reading {
                ProgressView().controlSize(.small)
                Text("Reading the QUAD-CAPTURE's settings…")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                Spacer()
            } else {
                Image(systemName: "info.circle").foregroundStyle(.secondary)
                Text("The QUAD-CAPTURE didn't send its settings. Shown here are the settings last saved on this Mac; the device's may differ.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                Spacer()
                Button("Try Again") { model.readDevice() }
                    .controlSize(.small)
                Button("Apply to Device") { model.applyAll() }
                    .controlSize(.small)
                Button { model.sync = .unknown } label: { Image(systemName: "xmark") }
                    .buttonStyle(.borderless)
                    .help("Dismiss")
            }
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 8)
        .background(.quaternary.opacity(0.4))
    }
}

struct AutoSensButton: View {
    @Environment(DeviceModel.self) private var model
    var body: some View {
        Button { model.pressAutoSens() } label: {
            Label("Auto-Sens", systemImage: model.autoSens == .off ? "wand.and.stars" : "wand.and.stars.inverse")
                .symbolEffect(.pulse, isActive: model.autoSens == .blinking)
                .foregroundStyle(model.autoSens == .off ? Color.primary : Color.accentColor)
        }
        .disabled(!model.isConnected)
        .help(help)
    }
    private var help: String {
        let mode = model.state.autoSensAuto ? "stops by itself" : "press again to stop"
        let state = switch model.autoSens {
        case .off: ""
        case .on: " Status: on."
        case .blinking: " Status: measuring."
        }
        return "Auto-Sens: play at full level and the device sets both input sensitivities (\(mode), margin \(model.state.autoSensMargin == 0 ? "0" : "−\(model.state.autoSensMargin)") dB; change in Settings).\(state)"
    }
}

struct ErrorBanner: View {
    let text: String
    let dismiss: () -> Void
    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: "exclamationmark.triangle.fill").foregroundStyle(.orange)
            Text(text).font(.callout)
            Spacer()
            Button(action: dismiss) { Image(systemName: "xmark") }.buttonStyle(.borderless)
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 8)
        .background(.orange.opacity(0.12))
    }
}

// MARK: - Cards

struct Card<Content: View>: View {
    let title: String
    let subtitle: String
    @ViewBuilder var content: Content
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            VStack(alignment: .leading, spacing: 2) {
                Text(title).font(.title3.weight(.semibold))
                Text(subtitle).font(.caption).foregroundStyle(.secondary)
            }
            content
        }
        .padding(16)
        .frame(maxHeight: .infinity, alignment: .top)
        .background(.background.secondary.opacity(0.6), in: RoundedRectangle(cornerRadius: 14))
        .overlay(RoundedRectangle(cornerRadius: 14).strokeBorder(.separator.opacity(0.5)))
    }
}

struct SectionLabel: View {
    let text: String
    var body: some View {
        Text(text).font(.caption.weight(.semibold)).foregroundStyle(.secondary).textCase(.uppercase)
    }
}

struct ChannelStrip: View {
    let channel: Int
    @Environment(DeviceModel.self) private var model

    private var ch: ChannelState { model.state.channels[channel] }

    private func binding(_ kp: WritableKeyPath<ChannelState, Int>) -> Binding<Int> {
        Binding(get: { model.state.channels[channel][keyPath: kp] },
                set: { _ in })   // writes go through model.setChannel in onChange
    }

    private func knob(_ title: String, _ kp: WritableKeyPath<ChannelState, Int>, _ param: Param,
                      _ range: ClosedRange<Int>, _ def: Int, size: CGFloat = 38,
                      _ fmt: @escaping (Int) -> String) -> some View {
        Knob(title: title, value: binding(kp), range: range, defaultValue: def, size: size, format: fmt) { v in
            model.setChannel(channel, param, v) { $0[keyPath: kp] = v }
        }
    }

    private func toggle(_ title: String, _ kp: WritableKeyPath<ChannelState, Bool>, _ param: Param) -> some View {
        Toggle(title, isOn: Binding(
            get: { model.state.channels[channel][keyPath: kp] },
            set: { v in model.setChannel(channel, param, v ? 1 : 0) { $0[keyPath: kp] = v } }))
        .toggleStyle(PillToggleStyle())
    }

    var body: some View {
        // Hardware labels: INPUT 1L takes Hi-Z (rear switch), INPUT 2R is low impedance only.
        Card(title: channel == 0 ? "Input 1L" : "Input 2R", subtitle: channel == 0 ? "Mic / Line / Hi-Z" : "Mic / Line") {
            VStack(alignment: .leading, spacing: 10) {
                SectionLabel(text: "Preamp")
                HStack(alignment: .center, spacing: 16) {
                    // 1 dB steps like the front-panel SENS knobs (raw value = 2 × dB).
                    Knob(title: "Sens", value: Binding(get: { ch.sens / 2 }, set: { _ in }), range: 0...54,
                         defaultValue: 0, size: 52, format: { Tables.dbText(Double($0)) }) { v in
                        model.setChannel(channel, .sens, v * 2) { $0.sens = v * 2 }
                    }
                    VStack(alignment: .leading, spacing: 6) {
                        toggle("Lo-Cut", \.loCut, .loCut)
                        toggle("Phase Ø", \.phase, .phase)
                    }
                    Spacer(minLength: 0)
                    if model.showMeters {
                        MeterGroup(title: "In", values: [model.meters.preamp[channel]], clipAt: -2, length: 72)
                    }
                }
            }
            Divider()
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    SectionLabel(text: "Compressor")
                    Spacer()
                    Toggle("Compressor", isOn: Binding(
                        get: { ch.compOn },
                        set: { v in model.setChannel(channel, .compOn, v ? 1 : 0) { $0.compOn = v } }))
                    .toggleStyle(.switch)
                    .controlSize(.mini)
                    .labelsHidden()
                }
                HStack(spacing: 10) {
                    CompressorCurve(channel: ch, inputDb: model.showMeters ? model.meters.preamp[channel] : nil)
                    if model.showMeters {
                        MeterGroup(title: "Out", values: [model.meters.compOut[channel]], clipAt: -2, length: 96)
                        MeterGroup(title: "GR", values: [model.meters.gainReduction[channel]], gainReduction: true, length: 96)
                    }
                }
                .frame(height: 118)
                Grid(horizontalSpacing: 6, verticalSpacing: 10) {
                    GridRow {
                        knob("Gate", \.gate, .gate, 0...50, 0) { $0 == 0 ? "Off" : Tables.dbText(Tables.gateDb($0)) }
                        knob("Threshold", \.threshold, .threshold, 0...50, 30) { Tables.dbText(Tables.thresholdDb($0)) }
                        knob("Ratio", \.ratio, .ratio, 0...8, 4) { Tables.ratio[$0] }
                    }
                    GridRow {
                        knob("Attack", \.attack, .attack, 0...25, 5) { Tables.msText(Tables.attackMs[$0]) }
                        knob("Release", \.release, .release, 0...45, 20) { Tables.msText(Tables.releaseMs[$0]) }
                        knob("Gain", \.gain, .gain, 0...74, 50) { Tables.dbText(Tables.gainDb($0)) }
                    }
                }
                .disabled(!ch.compOn)
            }
        }
        .frame(width: 262)
        .disabled(model.state.link && channel == 1)
        .overlay(alignment: .topTrailing) {
            if model.state.link && channel == 1 {
                Label("Follows Input 1L", systemImage: "link")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .padding(16)
            }
        }
    }
}

struct LinkToggle: View {
    @Environment(DeviceModel.self) private var model
    var body: some View {
        VStack {
            Spacer().frame(height: 150)
            Toggle(isOn: Binding(get: { model.state.link }, set: { model.setLink($0) })) {
                Image(systemName: "link")
                    .frame(width: 18)
            }
            .toggleStyle(.button)
            .help(model.state.link ? "Stereo link on: Input 2R follows Input 1L" : "Stereo link off")
            .accessibilityLabel("Stereo link")
            Text("Link").font(.caption2).foregroundStyle(.secondary)
        }
    }
}

struct MixerCard: View {
    @Environment(DeviceModel.self) private var model
    private let names = ["Input 1", "Input 2", "Coax 3/4"]

    var body: some View {
        Card(title: "Input Mixer", subtitle: "Input monitor levels into the direct mixer") {
            HStack(alignment: .bottom, spacing: 18) {
                ForEach(0..<3, id: \.self) { i in
                    Fader(title: names[i], db: Binding(get: { model.state.mixDb[i] }, set: { _ in })) { v in
                        model.setMix(i, db: v)
                    }
                }
                if model.showMeters {
                    MeterGroup(title: "Out", values: model.meters.mixOut, clipAt: 0, length: 190)
                        .padding(.bottom, 1)
                }
            }
            .padding(.top, 6)
            Text("The device's MIX knob balances these against computer playback, MONO sums the inputs, and OUTPUT sets the level of outputs 1L/2R and the headphones.")
                .font(.caption)
                .foregroundStyle(.tertiary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .frame(width: model.showMeters ? 280 : 240)
    }
}

// MARK: - Message log

struct MessageLog: View {
    @Environment(DeviceModel.self) private var model
    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Messages").font(.headline)
                Spacer()
                Button("Read Settings") { model.readDevice() }
                    .controlSize(.small)
                    .disabled(!model.isConnected)
                    .help("Send the parameter-block request (RQ1 01 00 00 00); the reply updates the panel")
                Button { model.log.removeAll() } label: { Image(systemName: "trash") }
                    .buttonStyle(.borderless)
                    .help("Clear")
            }
            ScrollViewReader { proxy in
                List(model.log) { line in
                    HStack(alignment: .firstTextBaseline, spacing: 6) {
                        Image(systemName: line.outgoing ? "arrow.up.right" : "arrow.down.left")
                            .foregroundStyle(line.outgoing ? Color.accentColor : .green)
                            .font(.caption)
                        Text(line.text)
                            .font(.system(size: 11, design: .monospaced))
                            .textSelection(.enabled)
                    }
                    .id(line.id)
                }
                .onChange(of: model.log.count) {
                    if let last = model.log.last { proxy.scrollTo(last.id, anchor: .bottom) }
                }
            }
        }
        .padding(12)
    }
}
