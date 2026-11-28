//
//  ISHXHomeHero.swift
//  iSHX
//
//  The top of the home screen, as on the website: the icon, "Welcome to
//  iSHX" and the animated macOS Terminal window that opens the shell. Above the
//  chats it scrolls away with them; with no chats it heads the checklist.
//

import SwiftUI

struct ISHXHomeHero: View {
    /// The line under the title.
    var subtitle: LocalizedStringKey = "Your first On-Device Agent is almost ready, or Open Shell Terminal."
    let openTerminal: () -> Void

    var body: some View {
        VStack(spacing: 14) {
            HStack(alignment: .center, spacing: 14) {
                Image("ISHXLogo")
                    .resizable()
                    .interpolation(.high)
                    .frame(width: 64, height: 64)
                    .clipShape(RoundedRectangle(cornerRadius: 15, style: .continuous))
                    .shadow(color: .black.opacity(0.25), radius: 10, y: 4)
                VStack(alignment: .leading, spacing: 2) {
                    Text("Welcome to iSHX")
                        .font(.system(size: 30, weight: .heavy))
                        .tracking(-0.8)
                        .foregroundStyle(
                            LinearGradient(colors: [.primary, .primary.opacity(0.7)],
                                           startPoint: .top, endPoint: .bottom))
                        .lineLimit(2)
                        .minimumScaleFactor(0.6)
                    Text(subtitle)
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .lineLimit(3)
                        .fixedSize(horizontal: false, vertical: true)
                }
                Spacer(minLength: 0)
            }
            ISHXTerminalWindowCard(open: openTerminal)
        }
        .frame(maxWidth: 520)
        .frame(maxWidth: .infinity)
        .accessibilityElement(children: .contain)
    }
}
