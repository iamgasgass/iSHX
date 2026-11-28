//
//  ISHXBackground.swift
//  iSHX
//
//  The backdrop every iSHX screen sits on: the iOS page colour of the
//  current appearance (black in Dark Mode, light in Light Mode), under Liquid
//  Glass rows and cards. It never forces an appearance.
//
//  `.ishxScreen()` puts it behind a Form or List (their own grey page is
//  hidden). Applied to the app's lists and forms in one sweep.
//

import SwiftUI

struct ISHXBackground: View {
    var body: some View {
        // The system's own page colour: pure black in Dark Mode, iOS's light
        // grouped grey in Light Mode. No tint: the glass carries the colour.
        Color(UIColor.systemGroupedBackground)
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

/// Every row of a Form or List on Liquid Glass instead of the system grey:
/// the sweep wraps each list's content in it. Rows that set their own
/// `listRowBackground` keep it (the closer modifier wins).
struct ISHXRows<Content: View>: View {
    @ViewBuilder var content: () -> Content

    var body: some View {
        Group { content() }
            .listRowBackground(ISHXRowBackground())
    }
}

/// A list row's backdrop: clear glass on iOS 26 (material before).
struct ISHXRowBackground: View {
    var body: some View {
        Color.clear
            .ishxGlass(fallback: .ultraThinMaterial, in: Rectangle())
    }
}
