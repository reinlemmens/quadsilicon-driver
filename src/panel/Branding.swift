// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import AppKit
import SwiftUI

/// The Sweele logo (sweele.be), black lettering in light mode, white in dark mode.
struct SweeleLogo: View {
    @Environment(\.colorScheme) private var scheme

    private static let light = load("sweele_logo")
    private static let dark = load("sweele_logo_dark")

    private static func load(_ name: String) -> NSImage? {
        Bundle.main.url(forResource: name, withExtension: "svg").flatMap { NSImage(contentsOf: $0) }
    }

    var body: some View {
        if let img = scheme == .dark ? Self.dark : Self.light {
            Image(nsImage: img)
                .resizable()
                .interpolation(.high)
                .aspectRatio(contentMode: .fit)
                .accessibilityLabel("Sweele")
        }
    }
}

/// Small "made by" mark for the bottom of the main window, linking to sweele.be.
struct SweeleBadge: View {
    @Environment(\.openURL) private var openURL
    @State private var hover = false

    var body: some View {
        Button { openURL(URL(string: "https://sweele.be")!) } label: {
            HStack(spacing: 6) {
                Text("made by").font(.caption2).foregroundStyle(.tertiary)
                SweeleLogo().frame(height: 26)
            }
            .opacity(hover ? 1 : 0.7)
        }
        .buttonStyle(.plain)
        .onHover { hover = $0 }
        .help("sweele.be")
    }
}

struct AboutView: View {
    private var version: String {
        let v = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let b = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        return "Version \(v) (\(b))"
    }

    var body: some View {
        VStack(spacing: 14) {
            SweeleLogo().frame(height: 72)
            VStack(spacing: 4) {
                Text("QuadSilicon").font(.title2.weight(.semibold))
                Text(version).font(.callout).foregroundStyle(.secondary)
            }
            Text("Control panel for the Roland QUAD-CAPTURE (UA-55) on Apple silicon.")
                .font(.callout)
                .multilineTextAlignment(.center)
            Link("sweele.be", destination: URL(string: "https://sweele.be")!)
            Text("QuadSilicon is an independent project, not affiliated with or endorsed by Roland Corporation. QUAD-CAPTURE is a trademark of Roland Corporation.")
                .font(.caption)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(28)
        .frame(width: 340)
    }
}
