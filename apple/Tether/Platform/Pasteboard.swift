//
//  Pasteboard.swift
//  Tether
//
//  One clipboard and image API over UIKit (iOS) and AppKit (macOS).
//

import SwiftUI
import UniformTypeIdentifiers

#if canImport(UIKit)
import UIKit
typealias PlatformImage = UIImage
#else
import AppKit
typealias PlatformImage = NSImage
#endif

extension Image {
    init(platformImage: PlatformImage) {
        #if canImport(UIKit)
        self.init(uiImage: platformImage)
        #else
        self.init(nsImage: platformImage)
        #endif
    }
}

enum Pasteboard {
    static var text: String? {
        #if canImport(UIKit)
        UIPasteboard.general.hasStrings ? UIPasteboard.general.string : nil
        #else
        NSPasteboard.general.string(forType: .string)
        #endif
    }

    // PNG bytes of the image on the pasteboard, converting other image types.
    static var png: Data? {
        #if canImport(UIKit)
        let pasteboard = UIPasteboard.general
        guard pasteboard.hasImages else { return nil }
        return pasteboard.data(forPasteboardType: UTType.png.identifier) ?? pasteboard.image?.pngData()
        #else
        let pasteboard = NSPasteboard.general
        if let png = pasteboard.data(forType: .png) { return png }
        guard let image = NSImage(pasteboard: pasteboard),
              let tiff = image.tiffRepresentation,
              let bitmap = NSBitmapImageRep(data: tiff)
        else { return nil }
        return bitmap.representation(using: .png, properties: [:])
        #endif
    }

    // Password managers mark secrets with these nspasteboard.org types so clipboard tools skip them.
    static var isConcealed: Bool {
        #if canImport(UIKit)
        false
        #else
        let skipped: Set<String> = ["org.nspasteboard.ConcealedType", "org.nspasteboard.TransientType"]
        return NSPasteboard.general.types?.contains { skipped.contains($0.rawValue) } ?? false
        #endif
    }

    // Increments whenever any app writes the pasteboard.
    static var changeCount: Int {
        #if canImport(UIKit)
        UIPasteboard.general.changeCount
        #else
        NSPasteboard.general.changeCount
        #endif
    }

    static func write(text: String) {
        #if canImport(UIKit)
        UIPasteboard.general.string = text
        #else
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(text, forType: .string)
        #endif
    }

    static func write(png: Data) {
        #if canImport(UIKit)
        UIPasteboard.general.setData(png, forPasteboardType: UTType.png.identifier)
        #else
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setData(png, forType: .png)
        #endif
    }
}
