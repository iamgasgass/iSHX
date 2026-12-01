//
//  ISHXHomeHero.swift
//  iSHX
//
//  The top of the home screen: the icon, "Welcome to iSHX" and a line whose
//  "Open Shell Terminal" opens the shell. Above the chats it scrolls away
//  with them; with no chats it heads the checklist.
//

import SwiftUI

struct ISHXHomeHero: View {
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
                    // "Open Shell Terminal" is a link in the accent colour.
                    Text("Your first On-Device Agent is almost ready, or [Open Shell Terminal](ishx-home://terminal).")
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .tint(.accentColor)
                        .lineLimit(3)
                        .fixedSize(horizontal: false, vertical: true)
                        .environment(\.openURL, OpenURLAction { _ in
                            openTerminal()
                            return .handled
                        })
                        .accessibilityAction(named: Text("Open Shell Terminal"), openTerminal)
                }
                Spacer(minLength: 0)
            }
        }
        .frame(maxWidth: 520)
        .frame(maxWidth: .infinity)
        .accessibilityElement(children: .contain)
    }
}
