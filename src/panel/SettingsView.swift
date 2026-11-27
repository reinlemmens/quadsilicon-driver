// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import SwiftUI

/// Device settings that Roland keeps out of the main panel: digital I/O, auto-sens behaviour,
/// firmware and factory reset. Opened with ⌘, (QuadSilicon > Settings…).
struct SettingsView: View {
    @Environment(DeviceModel.self) private var model
    @State private var confirmInitialize = false

    var body: some View {
        @Bindable var model = model
        Form {
            Section {
                Picker("Digital input", selection: Binding(
                    get: { model.state.digitalIn }, set: { model.setDigitalIn($0) })) {
                    Text("Auto").tag(true)
                    Text("Off").tag(false)
                }
                .help("Auto: receive COAXIAL IN (3/4) and follow its sample rate (clock EXTERNAL). Off: ignore it.")
                Picker("Digital output", selection: Binding(
                    get: { model.state.digitalOut }, set: { model.setDigitalOut($0) })) {
                    Text("Direct mix").tag(0)
                    Text("Wave out 1-2").tag(1)
                    Text("Wave out 3-4").tag(2)
                }
                .help("DIGITAL OUT SELECTOR: what COAXIAL OUT (3/4) sends. Direct mix is what you hear; wave out is computer playback. Silent at 192 kHz.")
            } header: {
                Text("Coaxial Digital I/O")
            }
            .disabled(!model.isConnected)

            Section {
                Picker("Mode", selection: Binding(
                    get: { model.state.autoSensAuto }, set: { model.setAutoSensMode($0) })) {
                    Text("Auto").tag(true)
                    Text("Manual").tag(false)
                }
                .help("Auto: finishes by itself after about 4 s without input. Manual: runs until you press AUTO-SENS again.")
                Picker("Margin", selection: Binding(
                    get: { model.state.autoSensMargin }, set: { model.setAutoSensMargin($0) })) {
                    ForEach(0...12, id: \.self) { v in
                        Text((v == 0 ? "0 dB" : "−\(v) dB") + (v == 6 ? " (default)" : "")).tag(v)
                    }
                }
                .help("Where the loudest level measured ends up: −6 dBFS (default) leaves headroom, 0 dBFS may clip, −12 dBFS is quieter.")
            } header: {
                Text("Auto-Sens")
            } footer: {
                Text("Start it with the Auto-Sens button in the toolbar or on the device, then play the loudest part. Turning a SENS knob cancels it.")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            .disabled(!model.isConnected)

            Section("Display") {
                Toggle("Show level meters", isOn: $model.showMeters)
            }

            Section {
                LabeledContent("Firmware") {
                    Text(model.sync == .synced ? DeviceInfo.versionText(model.info.main) : "—")
                        .textSelection(.enabled)
                }
                .help(model.sync == .synced ? String(format: "MAIN %08X, BIOS %08X", model.info.main, model.info.bios) : "")
                LabeledContent("BIOS") {
                    Text(model.sync == .synced ? DeviceInfo.versionText(model.info.bios) : "—")
                        .textSelection(.enabled)
                }
                LabeledContent("Settings") {
                    Text(syncText).foregroundStyle(.secondary)
                }
                HStack {
                    Button("Read Settings from Device") { model.readDevice() }
                    Spacer()
                    Button("Initialize…", role: .destructive) { confirmInitialize = true }
                }
                .disabled(!model.isConnected)
            } header: {
                Text("Device")
            }
        }
        .formStyle(.grouped)
        .frame(width: 440)
        .fixedSize(horizontal: false, vertical: true)
        .confirmationDialog("Reset the QUAD-CAPTURE to factory settings?", isPresented: $confirmInitialize) {
            Button("Initialize", role: .destructive) { model.initializeDevice() }
        } message: {
            Text("Every preamp, compressor, monitor mix and digital setting on the device goes back to its default. This can't be undone.")
        }
    }

    private var syncText: String {
        switch model.sync {
        case .synced: "In sync with the device"
        case .reading: "Reading…"
        case .unreadable: "The device didn't answer"
        case .unknown: model.isConnected ? "Not read" : "Not connected"
        }
    }
}
