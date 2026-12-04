//
//  MenuBarContent.swift
//  Tether
//
//  The macOS menu bar menu.
//

#if os(macOS)
import SwiftUI

struct MenuBarContent: View {
    @Environment(TetherViewModel.self) private var viewModel
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        if viewModel.appState == .connected {
            Text("Connected to \(viewModel.connectedDeviceName ?? "Desktop")")
            Button("Send Clipboard") {
                viewModel.sendClipboard()
            }
            Button("Get Clipboard") {
                viewModel.requestClipboard()
            }
        } else {
            Text("Not Connected")
        }

        Divider()

        Button("Open Tether") {
            openWindow(id: "main")
            NSApp.activate()
        }
        Divider()
        Button("Quit Tether") {
            NSApp.terminate(nil)
        }
        .keyboardShortcut("q")
    }
}
#endif
