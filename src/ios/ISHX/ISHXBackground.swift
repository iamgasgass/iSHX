//
//  ISHXBackground.swift
//  iSHX
//
//  The backdrop every iSHX screen sits on, in the manner of iLoader X: a deep
//  page with the accent colour glowing from the top, so Liquid Glass bars,
//  cards and controls have colour to refract instead of flat black.
//
//  `.ishxScreen()` puts it behind a Form or List (their own grey page is
//  hidden). Applied to the app's lists and forms in one sweep.
//

import SwiftUI

struct ISHXBackground: View {
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let dark = scheme == .dark
        ZStack {
            (dark ? Color(red: 0.035, green: 0.043, blue: 0.065)
                  : Color(red: 0.945, green: 0.958, blue: 0.985))
            // Accent glow from the top, as on iLoader X's pages.
            RadialGradient(
                colors: [Color.accentColor.opacity(dark ? 0.42 : 0.26), .clear],
                center: UnitPoint(x: 0.5, y: -0.08),
                startRadius: 0, endRadius: 520)
            // A second, fainter one low on the other side, for depth.
            RadialGradient(
                colors: [Color.accentColor.opacity(dark ? 0.16 : 0.10), .clear],
                center: UnitPoint(x: 1.05, y: 1.0),
                startRadius: 0, endRadius: 420)
        }
        .ignoresSafeArea()
        .allowsHitTesting(false)
    }
}

extension View {
    /// The iSHX page behind a Form / List / scroll view.
    func ishxScreen() -> some View {
        self
            .scrollContentBackground(.hidden)
            .background { ISHXBackground() }
    }
}
