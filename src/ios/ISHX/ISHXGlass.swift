//
//  ISHXGlass.swift
//  iSHX
//
//  One way to draw floating chrome: native Liquid Glass on iOS 26 and later,
//  the material it replaces on iOS 16–25. Every hand-made surface that used
//  `.background(.ultraThinMaterial, in: shape)` goes through here, so the
//  whole app reads as one glass UI (system bars, sheets and tab bars are
//  already glass with the iOS 26 SDK).
//

import SwiftUI

extension View {
    /// Liquid Glass behind the view, in `shape`.
    /// - interactive: the glass reacts to touch (buttons, chips).
    /// - tint: an optional colour mixed into the glass (prominent controls).
    /// - fallback: the material drawn instead before iOS 26.
    @ViewBuilder
    func ishxGlass<S: Shape>(fallback: Material = .ultraThinMaterial, in shape: S,
                             interactive: Bool = false, tint: Color? = nil) -> some View {
        if #available(iOS 26.0, *) {
            self.glassEffect(Self.ishxGlassStyle(interactive: interactive, tint: tint), in: shape)
        } else {
            self.background(fallback, in: shape)
        }
    }

    @available(iOS 26.0, *)
    private static func ishxGlassStyle(interactive: Bool, tint: Color?) -> Glass {
        var g = Glass.regular
        if let tint { g = g.tint(tint) }
        if interactive { g = g.interactive() }
        return g
    }
}

/// Groups glass shapes so they blend and morph into one another (iOS 26);
/// a plain container before that.
struct ISHXGlassGroup<Content: View>: View {
    var spacing: CGFloat = 8
    @ViewBuilder var content: () -> Content

    var body: some View {
        if #available(iOS 26.0, *) {
            GlassEffectContainer(spacing: spacing) { content() }
        } else {
            content()
        }
    }
}
