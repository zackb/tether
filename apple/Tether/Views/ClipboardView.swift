//
//  ClipboardView.swift
//  Tether
//
//  Clipboard sync interface: send/receive buttons, clipboard history.
//

import SwiftUI

struct ClipboardView: View {
    @Environment(TetherViewModel.self) private var viewModel

    var body: some View {
        NavigationStack {
            Group {
                if viewModel.appState != .connected {
                    notConnectedView
                } else {
                    connectedView
                }
            }
            .background(Color.groupedBackground)
            .navigationTitle("Clipboard")
        }
    }

    // MARK: - Not Connected

    private var notConnectedView: some View {
        VStack(spacing: 16) {
            Spacer()

            Image(systemName: "clipboard")
                .font(.system(size: 48))
                .foregroundStyle(.tertiary)
                .accessibilityHidden(true)

            Text("Connect to a device to sync clipboard")
                .font(.subheadline)
                .foregroundStyle(.secondary)

            Spacer()
        }
        .frame(maxWidth: .infinity)
    }

    // MARK: - Connected

    private var connectedView: some View {
        ScrollView {
            VStack(spacing: 20) {
                // Action Buttons
                HStack(spacing: 12) {
                    clipboardActionButton(
                        title: "Send to \(viewModel.peerKind.name)",
                        subtitle: "Copy \(ThisDevice.name) clipboard",
                        icon: "arrow.up.circle.fill",
                        color: .teal
                    ) {
                        viewModel.sendClipboard()
                    }

                    clipboardActionButton(
                        title: "Get from \(viewModel.peerKind.name)",
                        subtitle: "Fetch \(viewModel.peerKind.nameInSentence) clipboard",
                        icon: "arrow.down.circle.fill",
                        color: .indigo
                    ) {
                        viewModel.requestClipboard()
                    }
                }
                .padding(.horizontal)
                .padding(.top, 4)

                // History
                VStack(alignment: .leading, spacing: 12) {
                    Text("History")
                        .font(.headline)
                        .foregroundStyle(.secondary)
                        .padding(.horizontal)

                    if viewModel.clipboardHistory.isEmpty {
                        VStack(spacing: 12) {
                            Image(systemName: "clock.arrow.circlepath")
                                .font(.system(size: 32))
                                .foregroundStyle(.tertiary)
                                .accessibilityHidden(true)

                            Text("No clipboard activity yet")
                                .font(.subheadline)
                                .foregroundStyle(.secondary)
                        }
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 40)
                    } else {
                        LazyVStack(spacing: 8) {
                            ForEach(viewModel.clipboardHistory) { entry in
                                clipboardEntryRow(entry)
                            }
                        }
                        .padding(.horizontal)
                    }
                }
            }
            .padding(.vertical)
        }
    }

    // MARK: - Components

    private func clipboardActionButton(
        title: LocalizedStringKey,
        subtitle: LocalizedStringKey,
        icon: String,
        color: Color,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            VStack(alignment: .leading, spacing: 8) {
                Image(systemName: icon)
                    .font(.title)
                    .foregroundStyle(color)
                    .accessibilityHidden(true)

                VStack(alignment: .leading, spacing: 2) {
                    Text(title)
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(.primary)

                    Text(subtitle)
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(16)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
        }
        .buttonStyle(.plain)
    }

    private func clipboardEntryRow(_ entry: ClipboardEntry) -> some View {
        Button {
            if let image = entry.image {
                viewModel.copyImageToLocalClipboard(image)
            } else {
                viewModel.copyToLocalClipboard(entry.content)
            }
        } label: {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: entry.source.isRemote ? entry.peer.symbol : ThisDevice.symbol)
                    .font(.subheadline)
                    .foregroundStyle(entry.source.isRemote ? .indigo : .teal)
                    .frame(width: 24)
                    .padding(.top, 2)
                    .accessibilityHidden(true)

                VStack(alignment: .leading, spacing: 4) {
                    if let data = entry.image, let image = PlatformImage(data: data) {
                        Image(platformImage: image)
                            .resizable()
                            .scaledToFit()
                            .frame(maxHeight: 120)
                            .clipShape(RoundedRectangle(cornerRadius: 8))
                            .accessibilityLabel(entry.content)
                    } else {
                        Text(entry.content)
                            .font(.subheadline)
                            .foregroundStyle(.primary)
                            .lineLimit(3)
                    }

                    HStack(spacing: 6) {
                        Text(entry.source.displayName)
                            .font(.caption2.weight(.medium))
                            .foregroundStyle(entry.source.isRemote ? .indigo : .teal)

                        Text("·")
                            .foregroundStyle(.secondary)
                            .accessibilityHidden(true)

                        Text(entry.timestamp, style: .relative)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                    }
                }

                Spacer()

                Image(systemName: "doc.on.doc")
                    .font(.caption)
                    .foregroundStyle(.tertiary)
                    .accessibilityHidden(true)
            }
            .padding(14)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
        }
        .buttonStyle(.plain)
        .accessibilityHint("Copies to this \(ThisDevice.name)'s clipboard")
    }
}

#Preview {
    ClipboardView()
        .environment(TetherViewModel())
        .preferredColorScheme(.dark)
}
