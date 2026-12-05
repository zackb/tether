//
//  TetherApp.swift
//  Tether
//
//  Created by Zack Bartel on 4/12/26.
//

import SwiftUI
import TetherFramework

@main
struct TetherApp: App {
    #if os(iOS)
    @UIApplicationDelegateAdaptor(TetherAppDelegate.self) private var appDelegate
    #endif
    @State private var viewModel = TetherViewModel()
    @Environment(\.scenePhase) private var scenePhase
    @AppStorage(AppearancePreference.storageKey, store: AppearancePreference.sharedDefaults)
    private var appearance: AppearancePreference = .system

    var body: some Scene {
        WindowGroup(id: "main") {
            ContentView()
                .environment(viewModel)
                .preferredColorScheme(appearance.colorScheme)
                .onAppear {
                    viewModel.initialize()
                }
                #if os(iOS)
                // A Mac stays connected in the background; only iOS suspends.
                .onChange(of: scenePhase) { _, newPhase in
                    viewModel.handleScenePhase(newPhase)
                }
                #endif
            /*
            AppStoreScreenshots()
                          .preferredColorScheme(.dark)
             */
        }

        #if os(macOS)
        // Keeps Tether running, and connected, after its window closes.
        MenuBarExtra {
            MenuBarContent()
                .environment(viewModel)
        } label: {
            Image(systemName: "antenna.radiowaves.left.and.right")
                .onAppear {
                    // Launch at login starts with no window; the label still appears.
                    viewModel.initialize()
                }
        }
        #endif
    }
}
