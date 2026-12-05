//
//  SettingsView.swift
//  Tether
//
//  Device identity, paired devices list, and app information.
//

import SwiftUI
import TetherFramework
#if os(macOS)
import ServiceManagement
#endif

struct SettingsView: View {
    @Environment(TetherViewModel.self) private var viewModel

    @AppStorage(AppearancePreference.storageKey, store: AppearancePreference.sharedDefaults)
    private var appearance: AppearancePreference = .system

    @State private var showDeleteConfirm = false
    @State private var fingerprintToDelete: String?
    #if os(macOS)
    @State private var opensAtLogin = SMAppService.mainApp.status == .enabled
    #endif

    var body: some View {
        NavigationStack {
            List {
                // This Device
                Section {
                    HStack(spacing: 14) {
                        ZStack {
                            RoundedRectangle(cornerRadius: 10)
                                .fill(
                                    LinearGradient(
                                        colors: [.teal, .teal.opacity(0.7)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    )
                                )
                                .frame(width: 40, height: 40)

                            Image(systemName: ThisDevice.symbol)
                                .font(.body.weight(.medium))
                                .foregroundStyle(.white)
                        }
                        .accessibilityHidden(true)

                        VStack(alignment: .leading, spacing: 2) {
                            TextField("Device Name", text: Bindable(viewModel.certificateManager).localDeviceName)
                                .font(.body.weight(.medium))
                                .submitLabel(.done)

                            Text("This device")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }

                    if !viewModel.certificateManager.myFingerprint.isEmpty {
                        VStack(alignment: .leading, spacing: 6) {
                            Text("TLS Fingerprint")
                                .font(.caption)
                                .foregroundStyle(.secondary)

                            Text(formatFingerprint(viewModel.certificateManager.myFingerprint))
                                .font(.system(.caption, design: .monospaced))
                                .foregroundStyle(.primary)
                                .textSelection(.enabled)
                        }
                    }
                } header: {
                    Text("This Device")
                }

                // Paired Devices
                Section {
                    if viewModel.certificateManager.knownHosts.isEmpty {
                        HStack {
                            Spacer()
                            VStack(spacing: 8) {
                                Image(systemName: "shield.slash")
                                    .font(.title3)
                                    .foregroundStyle(.tertiary)
                                    .accessibilityHidden(true)

                                Text("No paired devices")
                                    .font(.subheadline)
                                    .foregroundStyle(.secondary)
                            }
                            .padding(.vertical, 20)
                            Spacer()
                        }
                    } else {
                        ForEach(
                            Array(viewModel.certificateManager.knownHosts.sorted(by: { $0.value < $1.value })),
                            id: \.key
                        ) { fingerprint, name in
                            HStack(spacing: 14) {
                                Image(systemName: "desktopcomputer")
                                    .font(.title3)
                                    .foregroundStyle(.teal)
                                    .frame(width: 32)
                                    .accessibilityHidden(true)

                                VStack(alignment: .leading, spacing: 2) {
                                    Text(name)
                                        .font(.body.weight(.medium))

                                    Text(formatFingerprint(String(fingerprint.prefix(16))) + "…")
                                        .font(.system(.caption2, design: .monospaced))
                                        .foregroundStyle(.secondary)
                                }

                                Spacer()
                            }
                            .accessibilityElement(children: .combine)
                            .swipeActions(edge: .trailing, allowsFullSwipe: true) {
                                Button(role: .destructive) {
                                    fingerprintToDelete = fingerprint
                                    showDeleteConfirm = true
                                } label: {
                                    Label("Unpair", systemImage: "trash")
                                }
                            }
                        }
                    }
                } header: {
                    Text("Paired Devices")
                } footer: {
                    if !viewModel.certificateManager.knownHosts.isEmpty {
                        Text("Swipe left on a device to unpair it.")
                    }
                }

                // Sync Settings
                Section {
                    Toggle(isOn: Bindable(viewModel).autoSyncClipboard) {
                        HStack(spacing: 14) {
                            Image(systemName: "arrow.triangle.2.circlepath")
                                .font(.title3)
                                .foregroundStyle(.teal)
                                .frame(width: 32)
                                .accessibilityHidden(true)
                            
                            VStack(alignment: .leading, spacing: 2) {
                                Text("Automatic Clipboard Sync")
                                    .font(.body.weight(.medium))
                                
                                Text("Write remote updates to system pasteboard")
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                    #if os(macOS)
                    Toggle(isOn: Bindable(viewModel).autoShareClipboard) {
                        HStack(spacing: 14) {
                            Image(systemName: "doc.on.clipboard")
                                .font(.title3)
                                .foregroundStyle(.teal)
                                .frame(width: 32)
                                .accessibilityHidden(true)

                            VStack(alignment: .leading, spacing: 2) {
                                Text("Share Copies Automatically")
                                    .font(.body.weight(.medium))

                                Text("Send what you copy here to the desktop")
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }

                    Toggle(isOn: $opensAtLogin) {
                        HStack(spacing: 14) {
                            Image(systemName: "power")
                                .font(.title3)
                                .foregroundStyle(.teal)
                                .frame(width: 32)
                                .accessibilityHidden(true)

                            Text("Open at Login")
                                .font(.body.weight(.medium))
                        }
                    }
                    .onChange(of: opensAtLogin) { _, enabled in
                        do {
                            if enabled {
                                try SMAppService.mainApp.register()
                            } else {
                                try SMAppService.mainApp.unregister()
                            }
                        } catch {
                            viewModel.errorMessage = "Could not change Open at Login: \(error.localizedDescription)"
                        }
                    }
                    #endif
                } header: {
                    Text("Sync Settings")
                } footer: {
                    #if os(macOS)
                    Text("Copies from password managers are never shared.")
                    #endif
                }

                #if os(iOS)
                Section {
                    Toggle(isOn: Bindable(viewModel).backgroundDelivery) {
                        HStack(spacing: 14) {
                            Image(systemName: "bell.badge")
                                .font(.title3)
                                .foregroundStyle(.teal)
                                .frame(width: 32)
                                .accessibilityHidden(true)

                            VStack(alignment: .leading, spacing: 2) {
                                Text("Background Delivery")
                                    .font(.body.weight(.medium))

                                Text("Receive files and clipboard while closed")
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                            }
                        }
                    }
                }
                #endif

                // Appearance
                Section {
                    Picker(selection: $appearance) {
                        ForEach(AppearancePreference.allCases) { option in
                            Text(option.label).tag(option)
                        }
                    } label: {
                        HStack(spacing: 14) {
                            Image(systemName: "circle.lefthalf.filled")
                                .font(.title3)
                                .foregroundStyle(.teal)
                                .frame(width: 32)
                                .accessibilityHidden(true)

                            Text("Appearance")
                                .font(.body.weight(.medium))
                        }
                    }
                } header: {
                    Text("Appearance")
                } footer: {
                    Text("Also applies to the Share extension.")
                }

                // Connection
                Section {
                    HStack {
                        Text("Status")
                        Spacer()
                        ConnectionStatusView(state: viewModel.appState)
                    }

                    if !viewModel.connection.serverFingerprint.isEmpty {
                        VStack(alignment: .leading, spacing: 6) {
                            Text("Server Fingerprint")
                                .font(.caption)
                                .foregroundStyle(.secondary)

                            Text(formatFingerprint(viewModel.connection.serverFingerprint))
                                .font(.system(.caption, design: .monospaced))
                                .foregroundStyle(.primary)
                                .textSelection(.enabled)
                        }
                    }
                } header: {
                    Text("Connection")
                }

                // About
                Section {
                    HStack {
                        Text("Version")
                        Spacer()
                        Text(appVersion)
                            .foregroundStyle(.secondary)
                            .textSelection(.enabled)
                    }

                    DisclosureGroup("Technical Details") {
                        HStack {
                            Text("Protocol")
                            Spacer()
                            Text("TCP + mTLS")
                                .foregroundStyle(.secondary)
                        }

                        HStack {
                            Text("Service Type")
                            Spacer()
                            Text("_tether._tcp")
                                .font(.system(.body, design: .monospaced))
                                .foregroundStyle(.secondary)
                        }

                        HStack {
                            Text("Daemon Port")
                            Spacer()
                            Text("5134")
                                .font(.system(.body, design: .monospaced))
                                .foregroundStyle(.secondary)
                        }
                    }
                } header: {
                    Text("About")
                }
            }
            .navigationTitle("Settings")
            .confirmationDialog(
                "Unpair Device",
                isPresented: $showDeleteConfirm,
                titleVisibility: .visible
            ) {
                Button("Unpair", role: .destructive) {
                    if let fp = fingerprintToDelete {
                        viewModel.unpair(fingerprint: fp)
                    }
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("This device will need to be paired again to connect.")
            }
        }
    }

    // MARK: - Helpers

    /// Marketing version and build number from the bundle, e.g. "1.5.2 (19)".
    private var appVersion: String {
        let info = Bundle.main.infoDictionary
        let version = info?["CFBundleShortVersionString"] as? String ?? "?"
        guard let build = info?["CFBundleVersion"] as? String else { return version }
        return "\(version) (\(build))"
    }

    private func formatFingerprint(_ fp: String) -> String {
        var result = ""
        for (i, char) in fp.enumerated() {
            if i > 0 && i % 2 == 0 { result += ":" }
            result.append(char)
        }
        return result
    }
}

private extension AppearancePreference {
    var label: LocalizedStringKey {
        switch self {
        case .system: "System"
        case .light: "Light"
        case .dark: "Dark"
        }
    }
}

#Preview {
    SettingsView()
        .environment(TetherViewModel())
        .preferredColorScheme(.dark)
}
