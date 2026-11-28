//
//  ISHXHomeHero.swift
//  iSHX
//
//  The top of the home screen, as on the website: the icon, a big "iSHX."
//  and the animated macOS Terminal window that opens the shell. Above the
//  chats it scrolls away with them; with no chats it heads the checklist.
//

import SwiftUI

struct ISHXHomeHero: View {
    /// The line under the title.
    var subtitle: LocalizedStringKey = "AI agent · Linux shell · iLoader X"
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
                    Text(verbatim: "iSHX.")
                        .font(.system(size: 44, weight: .heavy))
                        .tracking(-1.5)
                        .foregroundStyle(
                            LinearGradient(colors: [.primary, .primary.opacity(0.7)],
                                           startPoint: .top, endPoint: .bottom))
                        .lineLimit(1)
                        .minimumScaleFactor(0.7)
                    Text(subtitle)
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .lineLimit(2)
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
