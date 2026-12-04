//
//  ViewCompat.swift
//  Tether
//
//  SwiftUI modifiers that exist only on iOS, as no-ops on macOS.
//

import SwiftUI

extension Color {
    static var groupedBackground: Color {
        #if os(iOS)
        Color(.systemGroupedBackground)
        #else
        Color(nsColor: .windowBackgroundColor)
        #endif
    }
}

extension View {
    func inlineNavigationTitle() -> some View {
        #if os(iOS)
        navigationBarTitleDisplayMode(.inline)
        #else
        self
        #endif
    }

    func urlInput() -> some View {
        #if os(iOS)
        keyboardType(.URL).textInputAutocapitalization(.never)
        #else
        self
        #endif
    }

    func numberInput() -> some View {
        #if os(iOS)
        keyboardType(.numberPad)
        #else
        self
        #endif
    }
}

// How the UI names the device the app runs on.
enum ThisDevice {
    #if os(macOS)
    static let name = "Mac"
    static let symbol = "laptopcomputer"
    #else
    static let name = "iPhone"
    static let symbol = "iphone"
    #endif
}
