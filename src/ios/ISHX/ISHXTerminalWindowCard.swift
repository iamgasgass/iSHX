//
//  ISHXTerminalWindowCard.swift
//  iSHX
//
//  The home screen's way into the shell: a macOS Terminal window in
//  miniature (title bar with the three traffic lights, the pairing steps
//  typed out as on the website) with "Open Shell Terminal". Tapping anywhere on it opens the same
//  full-screen terminal as the toolbar's console menu › Shell Terminal.
//

import SwiftUI

struct ISHXTerminalWindowCard: View {
    let open: () -> Void

    @Environment(\.colorScheme) private var scheme
    @State private var cursorOn = true

    var body: some View {
        Button(action: open) {
            VStack(spacing: 0) {
                titleBar
                terminalBody
            }
            .background(bodyColor)
            .clipShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
            .overlay(
                RoundedRectangle(cornerRadius: 12, style: .continuous)
                    .strokeBorder(Color.primary.opacity(scheme == .dark ? 0.18 : 0.12), lineWidth: 0.5)
            )
            .shadow(color: .black.opacity(scheme == .dark ? 0.6 : 0.18), radius: 18, y: 8)
            .contentShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
        }
        .buttonStyle(ISHXPressStyle())
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text("Open Shell Terminal"))
        .accessibilityAddTraits(.isButton)
        .onAppear {
            withAnimation(.easeInOut(duration: 0.55).repeatForever(autoreverses: true)) {
                cursorOn = false
            }
        }
    }

    // MARK: Title bar (macOS: 28 pt, traffic lights at the left, title centred)

    private var titleBar: some View {
        ZStack {
            HStack(spacing: 8) {
                light(Color(red: 1.00, green: 0.373, blue: 0.341))   // close  #FF5F57
                light(Color(red: 0.996, green: 0.737, blue: 0.180))  // min    #FEBC2E
                light(Color(red: 0.157, green: 0.784, blue: 0.251))  // zoom   #28C840
                Spacer()
            }
            HStack(spacing: 5) {
                Image(systemName: "folder.fill")
                    .font(.system(size: 10))
                    .foregroundStyle(.secondary)
                Text(verbatim: "root@ishx — -sh — 80×24")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
        }
        .padding(.horizontal, 12)
        .frame(height: 28)
        .background(titleBarColor)
        .overlay(alignment: .bottom) {
            Rectangle().fill(Color.black.opacity(scheme == .dark ? 0.6 : 0.12)).frame(height: 0.5)
        }
    }

    private func light(_ c: Color) -> some View {
        Circle()
            .fill(c)
            .overlay(Circle().strokeBorder(Color.black.opacity(0.18), lineWidth: 0.5))
            .frame(width: 12, height: 12)
    }

    // MARK: Body

    private var terminalBody: some View {
        VStack(alignment: .leading, spacing: 3) {
            ForEach(Array(lines.enumerated()), id: \.offset) { _, line in
                lineView(line)
            }
            HStack(spacing: 0) {
                Text(verbatim: "root@ishx:~# ").foregroundStyle(promptColor)
                Text(verbatim: typing).foregroundStyle(textColor)
                Rectangle()
                    .fill(textColor)
                    .frame(width: 7, height: 13)
                    .opacity(cursorOn ? 1 : 0)
            }

            HStack {
                Spacer()
                Label {
                    Text("Open Shell Terminal")
                } icon: {
                    Image(systemName: "terminal.fill")
                }
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(.white)
                .padding(.horizontal, 16)
                .padding(.vertical, 9)
                .ishxGlass(fallback: .regularMaterial, in: Capsule(), interactive: true, tint: .accentColor)
                .background(Capsule().fill(Color.accentColor.opacity(0.85)))
                Spacer()
            }
            .padding(.top, 10)
        }
        .font(.system(size: 12, design: .monospaced))
        .frame(maxWidth: .infinity, alignment: .leading)
        // A fixed height for the screen, so the demo never moves what's below.
        .frame(height: 176, alignment: .top)
        .padding(.horizontal, 12)
        .padding(.top, 10)
        .padding(.bottom, 12)
        .task { await playDemo() }
    }

    // MARK: Demo: the rootshell steps, typed out (as on the website)

    private enum Line { case note(String), command(String), output(String), ok(String) }

    @State private var lines: [Line] = [.note("Welcome to iSHX · Alpine Linux aarch64")]
    @State private var typing = ""
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @ViewBuilder
    private func lineView(_ line: Line) -> some View {
        switch line {
        case .note(let t):
            Text(verbatim: t).foregroundStyle(textColor.opacity(0.55)).lineLimit(1)
        case .command(let t):
            HStack(spacing: 0) {
                Text(verbatim: "root@ishx:~# ").foregroundStyle(promptColor)
                Text(verbatim: t).foregroundStyle(textColor)
            }
            .lineLimit(1)
        case .output(let t):
            Text(verbatim: t).foregroundStyle(textColor.opacity(0.85)).lineLimit(1)
        case .ok(let t):
            (Text(verbatim: "✓ ").foregroundColor(promptColor) + Text(verbatim: t).foregroundColor(textColor))
                .lineLimit(1)
        }
    }

    private static let script: [(Line, UInt64)] = [
        (.command("ifconfig en0 > ifconfig.txt"), 300),
        (.command("./siboot-pair.wasm"), 400),
        (.output("iSHX runs siboot-pair as rootshell would."), 500),
        (.output("Waiting for Pair with siboot…"), 1200),
        (.ok("Paired. Next: siboot → iLoader X"), 900),
    ]

    private func playDemo() async {
        guard !reduceMotion else {
            lines = [.note("Welcome to iSHX · Alpine Linux aarch64"),
                     .command("./siboot-pair.wasm"), .ok("Paired. Next: siboot → iLoader X")]
            return
        }
        while !Task.isCancelled {
            lines = [.note("Welcome to iSHX · Alpine Linux aarch64")]
            typing = ""
            for (line, pause) in Self.script {
                if case .command(let cmd) = line {
                    try? await Task.sleep(nanoseconds: 450_000_000)
                    for ch in cmd {
                        guard !Task.isCancelled else { return }
                        typing.append(ch)
                        try? await Task.sleep(nanoseconds: UInt64.random(in: 35_000_000...75_000_000))
                    }
                    try? await Task.sleep(nanoseconds: 300_000_000)
                    typing = ""
                    lines.append(line)
                } else {
                    try? await Task.sleep(nanoseconds: pause * 1_000_000)
                    lines.append(line)
                }
            }
            try? await Task.sleep(nanoseconds: 4_000_000_000)
        }
    }

    // macOS Terminal's "Basic" profile follows the appearance: black on white
    // in Light Mode, white on black in Dark Mode.
    private var bodyColor: Color { scheme == .dark ? Color(white: 0.07) : .white }
    private var titleBarColor: Color { scheme == .dark ? Color(white: 0.20) : Color(white: 0.92) }
    private var textColor: Color { scheme == .dark ? Color(white: 0.92) : Color(white: 0.10) }
    private var promptColor: Color { scheme == .dark ? Color(red: 0.40, green: 0.85, blue: 0.45) : Color(red: 0.10, green: 0.55, blue: 0.20) }
}

/// A gentle press: the window sinks a little under the finger.
private struct ISHXPressStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? 0.98 : 1)
            .animation(.spring(response: 0.25, dampingFraction: 0.8), value: configuration.isPressed)
    }
}
