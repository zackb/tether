//
//  TetherViewModel.swift
//  Tether
//
//  Central observable driving the entire app: discovery, pairing,
//  clipboard sync, and file transfer.
//

import Foundation
import SwiftUI
import UniformTypeIdentifiers
import AVFoundation
import PhotosUI
import Security
import TetherFramework
internal import Network

// High-level app state.
enum AppConnectionState: Equatable {
    case disconnected
    case discovering
    case connecting
    case pairing
    case connected
}

// The top-level tab currently shown.
enum AppTab: Hashable {
    case dashboard
    case clipboard
    case files
    case camera
    case settings
}

// A clipboard history entry.
// The kind of device on the other end, from its `hello`. tetherd sends none.
enum PeerKind {
    case desktop, phone, tablet

    init(device: String?) {
        switch device {
        case "phone": self = .phone
        case "tablet": self = .tablet
        default: self = .desktop
        }
    }

    var name: String {
        switch self {
        case .desktop: "Desktop"
        case .phone: "iPhone"
        case .tablet: "iPad"
        }
    }

    // The name mid-sentence: "desktop", but still "iPhone".
    var nameInSentence: String {
        self == .desktop ? "desktop" : name
    }

    var symbol: String {
        switch self {
        case .desktop: "desktopcomputer"
        case .phone: "iphone"
        case .tablet: "ipad"
        }
    }
}

struct ClipboardEntry: Identifiable {
    let id = UUID()
    let content: String
    let timestamp: Date
    let source: ClipboardSource
    var image: Data? = nil // PNG bytes when the entry is an image
    var peer: PeerKind = .desktop // the sender, for remote entries

    enum ClipboardSource: Equatable {
        case local(String)
        case remote(String)
        
        var displayName: String {
            switch self {
            case .local(let name): return name
            case .remote(let name): return name
            }
        }

        var isRemote: Bool {
            if case .remote = self { return true }
            return false
        }
    }
}

// Tracks an active file transfer.
struct FileTransfer: Identifiable {
    enum Direction {
        case outgoing
        case incoming
    }

    let id: String // transfer_id
    var filename: String
    var totalSize: Int64
    var direction: Direction
    var bytesTransferred: Int64 = 0
    var isComplete = false
    var failed = false
    var savedURL: URL?

    var progress: Double {
        guard totalSize > 0 else { return 0 }
        return Double(bytesTransferred) / Double(totalSize)
    }
}

@Observable
final class TetherViewModel {
    private static let autoSyncClipboardKey = "TetherAutoSyncClipboard"
    private static let autoShareClipboardKey = "TetherAutoShareClipboard"

    // MARK: - Published State

    // Whether clipboard updates from remote devices are automatically written to the local pasteboard.
    var autoSyncClipboard: Bool = true {
        didSet {
            UserDefaults.standard.set(autoSyncClipboard, forKey: TetherViewModel.autoSyncClipboardKey)
        }
    }

    // Whether local copies are sent to the desktop as they happen. Used on macOS only,
    // because iOS apps cannot watch the pasteboard.
    var autoShareClipboard: Bool = true {
        didSet {
            UserDefaults.standard.set(autoShareClipboard, forKey: TetherViewModel.autoShareClipboardKey)
        }
    }

    #if os(iOS)
    // Wake over Bluetooth to receive files and offer the computer's clipboard. Opt-in.
    var backgroundDelivery: Bool = BackgroundDelivery.isEnabled {
        didSet {
            guard backgroundDelivery != oldValue else { return }
            BackgroundDelivery.shared.setEnabled(backgroundDelivery)
            if backgroundDelivery { dismissBackgroundDeliveryNudge() }
        }
    }

    private(set) var backgroundDeliveryNudgeDismissed =
        UserDefaults.standard.bool(forKey: BackgroundDelivery.nudgeDismissedKey)

    // Offered once a computer is connected, until turned on or dismissed.
    var showBackgroundDeliveryNudge: Bool {
        !backgroundDelivery && !backgroundDeliveryNudgeDismissed && appState == .connected && peerKind == .desktop
    }

    func dismissBackgroundDeliveryNudge() {
        backgroundDeliveryNudgeDismissed = true
        UserDefaults.standard.set(true, forKey: BackgroundDelivery.nudgeDismissedKey)
    }
    #endif

    // A "tap to copy" notification for this host was tapped: fetch its clipboard once connected.
    private var pendingClipboardFetch: String?

    // Overall connection state.
    private(set) var appState: AppConnectionState = .disconnected {
        // The Camera tab only offers Stop while connected.
        didSet { if appState != .connected { camera.stop() } }
    }

    // Name of the connected device, if any.
    private(set) var connectedDeviceName: String?

    // Whether the daemon answered hello with clipboard_image. Older daemons
    // would save a sent image to Downloads instead of the clipboard.
    private(set) var daemonSupportsClipboardImages = false

    // The port to dial for a camera stream, when the daemon announced camera support.
    private(set) var daemonCameraPort: UInt16?

    // What the connected peer is: tetherd, or another Tether app.
    private(set) var peerKind: PeerKind = .desktop

    // Clipboard history (most recent first).
    private(set) var clipboardHistory: [ClipboardEntry] = []

    // Active file transfers.
    private(set) var activeTransfers: [FileTransfer] = []

    // Completed file transfers.
    private(set) var completedTransfers: [FileTransfer] = []

    // Whether the pairing sheet should be presented.
    var showPairingSheet = false

    // The currently selected top-level tab.
    var selectedTab: AppTab = .dashboard

    // Status message for the pairing flow.
    private(set) var pairingStatus: String = ""

    // Which side asked. Inbound means a peer dialled us and this device is the
    // approver. Outbound means we asked and the peer's user decides.
    private(set) var pairingIsInbound = false

    // Error message to display, if any.
    var errorMessage: String?

    // MARK: - Services

    let certificateManager = CertificateManager()
    let discovery = BonjourDiscovery()
    let bluetooth = BluetoothDiscovery()
    let connection = TetherConnection()
    let server = TetherServer()
    let camera = CameraStreamer()

    // The chunk size for file transfers (48KB raw → 64KB base64).
    private let fileChunkSize = 48 * 1024
    private var hasInitialized = false
    // Pasteboard change count already handled, so our own writes are not sent back.
    private var pasteboardChangeCount = 0
    // The last clipboard value sent or received. Universal Clipboard copies a value the
    // iPhone wrote back onto the Mac's pasteboard, and this keeps it from going out again.
    private var lastSyncedText: String?
    private var lastSyncedImage: Data?
    private var pasteboardWatchTask: Task<Void, Never>?
    // Share Extension sessions accepted beside the main connection, until they hang up.
    @ObservationIgnored private var sideConnections: [ObjectIdentifier: TetherConnection] = [:]
    private var pendingReconnectTask: Task<Void, Never>?
    private var connectTimeoutTask: Task<Void, Never>?
    private var bluetoothLookupTask: Task<Void, Never>?
    private var autoConnectingFingerprint: String?

    // Direction of the current transport, set only from the connection state.
    // The trust gate keys off this; `pairingIsInbound` is UI state that messages move.
    private var connectionIsInbound = false
    private var manualDisconnect = false
    private var currentScenePhase: ScenePhase = .active

    // Consecutive failed reconnect attempts, used to space out the retries.
    private var reconnectAttempts = 0

    // Base delay before a reconnect attempt, doubled per consecutive failure.
    private static let reconnectBaseDelay: Double = 0.7

    // capped exponential backoff.
    private static let reconnectMaxDelay: Double = 30

    // How long a dial may sit unanswered before it is treated as failed.
    private static let connectTimeout: Double = 8

    private struct IncomingTransferBuffer {
        let filename: String
        let expectedSize: Int64
        var clipboard: String? = nil
        var data = Data()
        let sender: Sender
    }

    // Who sent a message, so replies and clipboard history go to the right device:
    // the main connection's peer, or a Share Extension on a side session.
    private struct Sender {
        let name: String
        let kind: PeerKind
        weak var connection: TetherConnection?
        // A share is an explicit request, so it writes the clipboard even with sync off.
        var isShare = false
    }

    private var mainSender: Sender {
        Sender(name: connectedDeviceName ?? "Desktop", kind: peerKind, connection: connection)
    }

    private var incomingTransfers: [String: IncomingTransferBuffer] = [:]

    // MARK: - Initialization

    // Call once at app startup.
    func initialize() {
        guard !hasInitialized else { return }
        hasInitialized = true

        if UserDefaults.standard.object(forKey: Self.autoSyncClipboardKey) != nil {
            autoSyncClipboard = UserDefaults.standard.bool(forKey: Self.autoSyncClipboardKey)
        }
        if UserDefaults.standard.object(forKey: Self.autoShareClipboardKey) != nil {
            autoShareClipboard = UserDefaults.standard.bool(forKey: Self.autoShareClipboardKey)
        }
        
        certificateManager.initialize()
        discovery.localFingerprint = certificateManager.myFingerprint
        discovery.localDeviceName = certificateManager.localDeviceName
        
        setupConnectionHandlers()
        setupServerHandlers()
        #if os(iOS)
        setupBackgroundDelivery()
        #endif
        startDiscovery()
        startServer()
        scheduleAutoReconnectAttempt()
        #if os(macOS)
        watchPasteboard()
        #endif
    }

    #if os(iOS)
    private func setupBackgroundDelivery() {
        let delivery = BackgroundDelivery.shared
        delivery.isConnectedInForeground = { [weak self] fingerprint in
            guard let self else { return false }
            return self.appState == .connected && self.connection.serverFingerprint == fingerprint
        }
        delivery.onFilesTap = { [weak self] in
            self?.selectedTab = .files
        }
        delivery.onClipboardTap = { [weak self] fingerprint in
            self?.fetchClipboard(from: fingerprint)
        }
        collectBackgroundFiles()
    }

    // Files the doorbell fetched while the app was suspended, for the Files tab.
    private func collectBackgroundFiles() {
        for record in ReceivedFiles.takeBackground() {
            var transfer = FileTransfer(
                id: UUID().uuidString,
                filename: record.filename,
                totalSize: record.size,
                direction: .incoming,
                bytesTransferred: record.size,
                isComplete: true
            )
            transfer.savedURL = record.url
            completedTransfers.insert(transfer, at: 0)
        }
    }
    #endif

    // One clipboard_get to `fingerprint`, now if it is connected, or after its hello.
    private func fetchClipboard(from fingerprint: String) {
        if appState == .connected, connection.serverFingerprint == fingerprint {
            connection.send(.clipboardGet())
        } else {
            pendingClipboardFetch = fingerprint
        }
    }

    // MARK: - Discovery

    func startDiscovery(forceRestart: Bool = false) {
        discovery.startScanning(forceRestart: forceRestart)
        if appState == .disconnected {
            appState = .discovering
        }
    }

    func stopDiscovery(clearHosts: Bool = false) {
        discovery.stopScanning(clearHosts: clearHosts)
    }

    func refreshDiscovery() {
        startDiscovery(forceRestart: true)
        scheduleAutoReconnectAttempt()
    }

    func handleScenePhase(_ phase: ScenePhase) {
        currentScenePhase = phase

        switch phase {
        case .active:
            #if os(iOS)
            collectBackgroundFiles()
            #endif
            manualDisconnect = false
            reconnectAttempts = 0
            reloadIdentityIfNeeded()
            startServer()
            refreshDiscovery()
        case .background:
            pendingReconnectTask?.cancel()
            pendingReconnectTask = nil
            connectTimeoutTask?.cancel()
            connectTimeoutTask = nil
            bluetoothLookupTask?.cancel()
            bluetoothLookupTask = nil
            // iOS takes the camera from background apps
            camera.stop()
            suspendForBackground()
        default:
            break
        }
    }

    // MARK: - Connection

    // A launch while the phone was locked can leave the identity unloaded; load it now.
    // Returns the identity if one is available.
    @discardableResult
    private func reloadIdentityIfNeeded() -> SecIdentity? {
        if let identity = certificateManager.getIdentity() { return identity }
        guard certificateManager.reloadIdentityIfNeeded() else { return nil }
        discovery.localFingerprint = certificateManager.myFingerprint
        discovery.localDeviceName = certificateManager.localDeviceName
        return certificateManager.getIdentity()
    }

    // User-facing message when the TLS identity failed to bootstrap, including the
    // failing Keychain step when one was recorded.
    private var identityErrorMessage: String {
        let base = "TLS identity not available. Unlock this device and try again."
        guard let detail = certificateManager.lastIdentityError else { return base }
        return "\(base) (\(detail))"
    }

    // Connect to a discovered host.
    func connectTo(host: DiscoveredHost) {
        guard let identity = reloadIdentityIfNeeded() else {
            errorMessage = identityErrorMessage
            return
        }

        manualDisconnect = false
        appState = .connecting
        connectedDeviceName = host.name
        // Persist the service name so the Share Extension can connect without discovery.
        // A Bluetooth-found host's name is not a Bonjour service name.
        if case .service = host.endpoint {
            ShareSender.persistServiceName(host.name, fingerprint: host.fingerprint)
        }
        connection.connect(to: host.endpoint, identity: identity)
        startConnectTimeout()
    }

    // Connect by IP address and port.
    func connectTo(host: String, port: UInt16) {
        guard let identity = reloadIdentityIfNeeded() else {
            errorMessage = identityErrorMessage
            return
        }

        manualDisconnect = false
        appState = .connecting
        connectedDeviceName = host
        connection.connect(host: host, port: port, identity: identity)
        startConnectTimeout()
    }

    // Forget a paired host and how to reach it.
    func unpair(fingerprint: String) {
        certificateManager.removeKnownHost(fingerprint: fingerprint)
        ShareSender.forgetEndpoint(fingerprint: fingerprint)
    }

    // Disconnect from the daemon.
    func disconnect() {
        manualDisconnect = true
        pendingReconnectTask?.cancel()
        pendingReconnectTask = nil
        connectTimeoutTask?.cancel()
        connectTimeoutTask = nil
        bluetoothLookupTask?.cancel()
        bluetoothLookupTask = nil
        reconnectAttempts = 0
        autoConnectingFingerprint = nil
        certificateManager.lastConnectedFingerprint = nil // Also clear last connection
        connection.disconnect()
        appState = .disconnected
        connectedDeviceName = nil
        pairingStatus = ""
    }

    // MARK: - Clipboard

    // Send the current local clipboard content to the daemon.
    func sendClipboard() {
        // Text wins when both are present, matching the daemon.
        let text = Pasteboard.text
        if text == nil, let png = Pasteboard.png {
            sendClipboardImage(png)
            return
        }
        guard let text, !text.isEmpty else {
            errorMessage = "Clipboard is empty."
            return
        }
        sendClipboardText(text)
    }

    private func sendClipboardText(_ text: String) {
        connection.send(.clipboardSet(text))
        noteSynced(text: text)

        let localName = certificateManager.localDeviceName
        let entry = ClipboardEntry(content: text, timestamp: Date(), source: .local(localName))
        clipboardHistory.insert(entry, at: 0)

        // Keep the history manageable
        if clipboardHistory.count > 50 {
            clipboardHistory = Array(clipboardHistory.prefix(50))
        }
    }

    // Send PNG bytes to the daemon's clipboard as a file transfer tagged "set".
    private func sendClipboardImage(_ png: Data) {
        guard daemonSupportsClipboardImages else {
            errorMessage = "Update Tether on your computer to send images."
            return
        }
        // Same cap the daemon enforces.
        guard png.count <= 32 * 1024 * 1024 else {
            errorMessage = "Image is too large to send (32 MB max)."
            return
        }
        sendFile(data: png, filename: "clipboard.png", clipboard: "set")
        noteSynced(image: png)

        let size = ByteCountFormatter.string(fromByteCount: Int64(png.count), countStyle: .file)
        let entry = ClipboardEntry(content: "Image, \(size)", timestamp: Date(), source: .local(certificateManager.localDeviceName), image: png)
        clipboardHistory.insert(entry, at: 0)
        if clipboardHistory.count > 50 {
            clipboardHistory = Array(clipboardHistory.prefix(50))
        }
    }

    // Answer a peer's clipboard_get the way tetherd does: an image as a "content" transfer
    // when there is no text and the peer takes images, otherwise the text.
    private func answerClipboardRequest() {
        // Password-manager secrets never leave this device.
        if Pasteboard.isConcealed {
            connection.send(.clipboardContent(""))
            return
        }
        let text = Pasteboard.text
        if text == nil, daemonSupportsClipboardImages, let png = Pasteboard.png, png.count <= 32 * 1024 * 1024 {
            sendFile(data: png, filename: "clipboard.png", clipboard: "content")
            return
        }
        connection.send(.clipboardContent(text ?? ""))
    }

    // Request the current clipboard from the daemon.
    func requestClipboard() {
        connection.send(.clipboardGet())
    }

    // Send an OTP code to the tetherd vault (`new_otp`).
    // The daemon stores it so the browser extension can retrieve it via `request_otp`.
    func sendNewOtp(_ code: String, source: String = "iPhone") {
        connection.send(.newOtp(code, source: source))
    }

    // Copy a clipboard entry to the local pasteboard.
    func copyToLocalClipboard(_ text: String) {
        Pasteboard.write(text: text)
        pasteboardChangeCount = Pasteboard.changeCount
    }

    // Copy PNG bytes to the local pasteboard.
    func copyImageToLocalClipboard(_ png: Data) {
        Pasteboard.write(png: png)
        pasteboardChangeCount = Pasteboard.changeCount
    }

    private func noteSynced(text: String) {
        lastSyncedText = text
        lastSyncedImage = nil
    }

    private func noteSynced(image png: Data) {
        lastSyncedImage = png
        lastSyncedText = nil
    }

    #if os(macOS)
    // macOS posts no pasteboard notification, so poll the change count like other clipboard tools.
    private func watchPasteboard() {
        pasteboardChangeCount = Pasteboard.changeCount
        pasteboardWatchTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(500))
                self?.shareLocalPasteboardChange()
            }
        }
    }

    // Send a local copy to the desktop. Quiet on failure, unlike the Send button.
    private func shareLocalPasteboardChange() {
        let count = Pasteboard.changeCount
        guard count != pasteboardChangeCount else { return }
        pasteboardChangeCount = count
        guard autoShareClipboard, appState == .connected, !Pasteboard.isConcealed else { return }

        // A value already synced is an echo, such as Universal Clipboard returning the peer's write.
        if let text = Pasteboard.text, !text.isEmpty {
            guard text != lastSyncedText else { return }
            sendClipboardText(text)
        } else if daemonSupportsClipboardImages, let png = Pasteboard.png, png.count <= 32 * 1024 * 1024 {
            guard png != lastSyncedImage else { return }
            sendClipboardImage(png)
        }
    }
    #endif

    // MARK: - File Transfer

    // A file in a batch: its name and how to read it when its turn comes.
    private typealias BatchItem = (filename: String, load: @Sendable () async throws -> Data)

    // Send files picked in the document picker.
    func sendFiles(urls: [URL]) {
        sendBatch(urls.map { url -> BatchItem in
            (url.lastPathComponent, {
                let isSecurityScoped = url.startAccessingSecurityScopedResource()
                defer { if isSecurityScoped { url.stopAccessingSecurityScopedResource() } }
                return try Data(contentsOf: url)
            })
        })
    }

    // Send photos picked in the photo library, as their original encoding.
    func sendPhotos(_ items: [PhotosPickerItem]) {
        sendBatch(items.map { item -> BatchItem in
            let ext = item.supportedContentTypes.first?.preferredFilenameExtension ?? "jpg"
            return ("Image_\(UUID().uuidString.prefix(6)).\(ext)", {
                guard let data = try await item.loadTransferable(type: Data.self) else {
                    throw CocoaError(.fileReadUnknown)
                }
                return data
            })
        })
    }

    // Send raw data to the daemon. A clipboard transfer stays out of the Files tab.
    func sendFile(data fileData: Data, filename: String, clipboard: String? = nil) {
        let transferId = UUID().uuidString
        if clipboard == nil {
            activeTransfers.append(FileTransfer(
                id: transferId,
                filename: filename,
                totalSize: Int64(fileData.count),
                direction: .outgoing
            ))
        }

        Task.detached { [weak self] in
            guard let self else { return }

            do {
                try await self.streamFile(fileData, filename: filename, transferId: transferId, clipboard: clipboard)
            } catch {
                await MainActor.run {
                    self.markTransferFailed(transferId)
                    self.errorMessage = "File transfer error from daemon: \(error.localizedDescription)"
                }
            }
        }
    }

    // Send files one after another so only one is in memory at a time.
    // Every row shows up right away; a file that can't be read fails alone.
    private func sendBatch(_ items: [BatchItem]) {
        guard !items.isEmpty else { return }
        let transferIds = items.map { item in
            let transferId = UUID().uuidString
            activeTransfers.append(FileTransfer(
                id: transferId,
                filename: item.filename,
                totalSize: 0,
                direction: .outgoing
            ))
            return transferId
        }

        Task.detached { [weak self] in
            guard let self else { return }

            var failures = 0
            for (index, (item, transferId)) in zip(items, transferIds).enumerated() {
                // The connection drops sends silently once it's gone, so stop here.
                guard await MainActor.run(body: { self.appState == .connected }) else {
                    await MainActor.run { transferIds[index...].forEach(self.markTransferFailed) }
                    failures += transferIds.count - index
                    break
                }

                do {
                    let fileData = try await item.load()
                    await MainActor.run {
                        if let idx = self.activeTransfers.firstIndex(where: { $0.id == transferId }) {
                            self.activeTransfers[idx].totalSize = Int64(fileData.count)
                        }
                    }
                    try await self.streamFile(fileData, filename: item.filename, transferId: transferId, clipboard: nil)
                } catch {
                    await MainActor.run { self.markTransferFailed(transferId) }
                    failures += 1
                }
            }

            if failures > 0 {
                let message = items.count == 1
                    ? "Could not send \(items[0].filename)."
                    : "\(failures) of \(items.count) files could not be sent."
                await MainActor.run { self.errorMessage = message }
            }
        }
    }

    // Stream one file to the daemon as file_start, paced file_chunks, file_end.
    private nonisolated func streamFile(
        _ fileData: Data,
        filename: String,
        transferId: String,
        clipboard: String?
    ) async throws {
        await MainActor.run {
            self.connection.send(.fileStart(
                filename: filename,
                size: Int64(fileData.count),
                transferId: transferId,
                clipboard: clipboard
            ))
        }

        var offset = 0
        var chunkIndex = 0
        while offset < fileData.count {
            let end = min(offset + fileChunkSize, fileData.count)
            let base64 = fileData[offset..<end].base64EncodedString()
            let index = chunkIndex

            await MainActor.run {
                self.connection.send(.fileChunk(
                    transferId: transferId,
                    chunkIndex: index,
                    data: base64
                ))

                if let idx = self.activeTransfers.firstIndex(where: { $0.id == transferId }) {
                    self.activeTransfers[idx].bytesTransferred = Int64(end)
                }
            }

            offset = end
            chunkIndex += 1

            // Small delay to avoid overwhelming the connection
            try await Task.sleep(for: .milliseconds(10))
        }

        await MainActor.run {
            self.connection.send(.fileEnd(transferId: transferId))
        }
    }

    private func markTransferFailed(_ transferId: String) {
        if let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
            activeTransfers[idx].failed = true
        }
    }

    // MARK: - Private — Connection Handlers

    private func setupConnectionHandlers() {
        discovery.onHostsChanged = { [weak self] _ in
            self?.scheduleAutoReconnectAttempt()
        }

        connection.onStateChange = { [weak self] state in
            guard let self else { return }
            switch state {
            case .connected(let isInbound):
                if let expected = self.autoConnectingFingerprint, !isInbound,
                   self.connection.serverFingerprint != expected {
                    self.autoConnectingFingerprint = nil
                    self.connection.disconnect()
                    return
                }
                self.cancelConnectTimeout()
                self.pendingReconnectTask?.cancel()
                self.pendingReconnectTask = nil
                self.autoConnectingFingerprint = nil
                self.reconnectAttempts = 0
                self.certificateManager.lastConnectedFingerprint = self.connection.serverFingerprint
                if let endpoint = self.connection.resolvedEndpoint {
                    // inbound remote port is tetherd's ephemeral source port, assume default 5134. TETHER_PORT users need the daemon to advertise its port in hello.
                    ShareSender.persistEndpoint(
                        fingerprint: self.connection.serverFingerprint,
                        host: endpoint.host,
                        port: isInbound ? 5134 : endpoint.port
                    )
                }
                self.handleConnected(isInbound: isInbound)
            case .disconnected:
                self.cancelConnectTimeout()
                self.autoConnectingFingerprint = nil
                self.appState = .disconnected
                if self.currentScenePhase == .active {
                    self.scheduleAutoReconnectAttempt()
                }
            case .failed(let msg):
                self.cancelConnectTimeout()
                let wasAutoReconnect = self.autoConnectingFingerprint != nil
                self.autoConnectingFingerprint = nil
                self.appState = .disconnected
                if self.currentScenePhase == .active && !wasAutoReconnect {
                    self.errorMessage = "Connection failed: \(msg)"
                }
                if self.currentScenePhase == .active {
                    self.scheduleAutoReconnectAttempt()
                }
            case .connecting:
                self.appState = .connecting
            }
        }

        connection.onMessage = { [weak self] message in
            self?.handleMessage(message)
        }
    }

    private func setupServerHandlers() {
        server.onNewConnection = { [weak self] incomingConn, incomingFingerprint in
            guard let self = self else { return }

            guard self.appState != .connected else {
                #if os(macOS)
                // A paired iPhone's Share Extension dials in on its own session.
                if self.certificateManager.isHostKnown(incomingFingerprint) {
                    self.acceptSideConnection(incomingConn, fingerprint: incomingFingerprint)
                    return
                }
                #endif
                incomingConn.cancel()
                return
            }
            if self.appState == .connecting || self.appState == .pairing {
                self.cancelConnectTimeout()
                self.pendingReconnectTask?.cancel()
                self.pendingReconnectTask = nil
                self.autoConnectingFingerprint = nil
                self.showPairingSheet = false
            }

            // We just received an incoming connection from a peer!
            // We give it to our connection manager and start decoding.
            self.connection.accept(incomingConnection: incomingConn, fingerprint: incomingFingerprint)
            
            // Note: `onStateChange` will automatically transition us to .connected 
            // and trigger `handleConnected()` which checks if it's already paired.
        }
    }
    
    private func startServer() {
        guard let identity = certificateManager.getIdentity() else { return }
        #if os(macOS)
        // tetherd's port: the iPhone's Share Extension dials a saved host and port,
        // and saves 5134 when the Mac was the one that dialled.
        let preferredPort: UInt16? = 5134
        #else
        let preferredPort: UInt16? = nil
        #endif
        server.start(
            identity: identity,
            localDeviceName: certificateManager.localDeviceName,
            fingerprint: certificateManager.myFingerprint,
            preferredPort: preferredPort
        )
    }

    #if os(macOS)
    // Takes what the Share Extension sends (links, text, codes, files, clipboard images)
    // and replies on the same session, which the extension closes when done.
    private func acceptSideConnection(_ incoming: NWConnection, fingerprint: String) {
        let side = TetherConnection()
        let id = ObjectIdentifier(side)
        let name = certificateManager.knownHosts[fingerprint] ?? "iPhone"
        var kind = PeerKind.phone
        side.onMessage = { [weak self, weak side] message in
            guard let self, let side else { return }
            switch message.parsedCommand {
            case .hello:
                // The extension asks before sending a clipboard image.
                kind = PeerKind(device: message.device)
                side.send(.hello(features: ["clipboard_image"]))
            case .openUrl, .clipboardSet, .newOtp, .fileStart, .fileChunk, .fileEnd:
                self.handleMessage(message, from: Sender(name: name, kind: kind, connection: side, isShare: true))
            default:
                break
            }
        }
        side.onStateChange = { [weak self] state in
            switch state {
            case .disconnected, .failed:
                // disconnect() reports .disconnected again; the removal stops that loop.
                guard let side = self?.sideConnections.removeValue(forKey: id) else { return }
                side.disconnect()
            default:
                break
            }
        }
        sideConnections[id] = side
        side.accept(incomingConnection: incoming, fingerprint: fingerprint)
    }
    #endif

    // Open a link a paired peer shared. Same rule as tetherd: http(s) with a host only.
    private func openPeerLink(_ link: String) {
        #if os(macOS)
        guard let url = URL(string: link),
              let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https",
              url.host() != nil
        else { return }
        NSWorkspace.shared.open(url)
        #endif
    }

    private func handleConnected(isInbound: Bool = false) {
        connectionIsInbound = isInbound
        let serverFP = connection.serverFingerprint

        if certificateManager.isHostKnown(serverFP) {
            // Already paired — go straight to connected
            appState = .connected
            connectedDeviceName = certificateManager.knownHosts[serverFP] ?? connectedDeviceName
            sendHello()
        } else {
            // Need to pair
            pairingIsInbound = isInbound
            if isInbound {
                // If it's an inbound connection, we wait for the client to send us a pair_request.
                // We don't send one ourselves over their established tunnel.
                appState = .pairing
                // The UI will update when we actually receive the .pairRequest command
            } else {
                appState = .pairing
                showPairingSheet = true
                // Another Tether app prompts its user and sends nothing until they answer.
                // tetherd replaces this with pair_pending and its CLI hint.
                let peerName = connectedDeviceName ?? "the other device"
                pairingStatus = "Waiting for approval on \(peerName)...\n\nAccept the pairing request there to finish."

                let deviceName = certificateManager.localDeviceName
                connection.send(.pairRequest(deviceName: deviceName))
            }
        }
    }

    private func scheduleAutoReconnectAttempt() {
        guard shouldAutoReconnect else { return }
        guard autoConnectingFingerprint == nil else { return }

        // delay is also mDNS's window to answer
        let delay = min(
            Self.reconnectBaseDelay * pow(2, Double(reconnectAttempts)),
            Self.reconnectMaxDelay
        )

        pendingReconnectTask?.cancel()
        pendingReconnectTask = Task { [weak self] in
            try? await Task.sleep(for: .seconds(delay))
            guard !Task.isCancelled else { return }
            await MainActor.run {
                self?.attemptAutoReconnect()
            }
        }
    }

    private var shouldAutoReconnect: Bool {
        if manualDisconnect {
            return false
        }

        switch appState {
        case .disconnected, .discovering:
            return true
        case .connecting, .pairing, .connected:
            return false
        }
    }

    private func attemptAutoReconnect() {
        guard shouldAutoReconnect else { return }

        // If we have a last connected fingerprint, prioritize it.
        let targetFingerprint = certificateManager.lastConnectedFingerprint

        let matchingHosts: [DiscoveredHost]
        if let targetFingerprint {
            matchingHosts = discovery.hosts.filter { $0.fingerprint == targetFingerprint }
        } else {
            // Fallback to any host if we don't have a record,
            // but ONLY if there's exactly one host found.
            matchingHosts = discovery.hosts.count == 1 ? discovery.hosts : []
        }

        // Stay silent when the identity is missing; the error belongs to a user-initiated
        // connect, not to a background reconnect on every launch.
        guard reloadIdentityIfNeeded() != nil else { return }

        if let targetHost = matchingHosts.first {
            reconnectAttempts += 1
            autoConnectingFingerprint = targetHost.fingerprint
            connectTo(host: targetHost)
            return
        }

        // discovery found nothing.
        guard let targetFingerprint, certificateManager.isHostKnown(targetFingerprint) else { return }

        // mDNS may be blocked: ask the daemon for its addresses over the Bluetooth bond.
        // Only once permission is granted, so a reconnect never raises the prompt.
        guard BluetoothDiscovery.isAuthorized else {
            dialKnownHost(targetFingerprint, bluetoothHosts: [])
            return
        }
        guard bluetoothLookupTask == nil else { return }
        bluetoothLookupTask = Task { [weak self] in
            guard let bluetooth = self?.bluetooth else { return }
            let hosts = await bluetooth.lookup()
            await MainActor.run {
                guard let self, !Task.isCancelled else { return }
                self.bluetoothLookupTask = nil
                self.dialKnownHost(targetFingerprint, bluetoothHosts: hosts)
            }
        }
    }

    // Dial a pinned host Bonjour did not find: its Bluetooth-reported address, else the last
    // endpoint that worked.
    private func dialKnownHost(_ fingerprint: String, bluetoothHosts: [DiscoveredHost]) {
        guard shouldAutoReconnect, certificateManager.lastConnectedFingerprint == fingerprint else { return }

        if let host = bluetoothHosts.first(where: { $0.fingerprint == fingerprint }) {
            reconnectAttempts += 1
            autoConnectingFingerprint = fingerprint
            connectTo(host: host)
            return
        }

        guard let endpoint = ShareSender.endpoint(for: fingerprint) else { return }
        reconnectAttempts += 1
        autoConnectingFingerprint = fingerprint
        connectTo(host: endpoint.host, port: endpoint.port)
    }

    // Fail a dial that the network never answers, so the reconnect loop can back off and try again.
    private func startConnectTimeout() {
        connectTimeoutTask?.cancel()
        connectTimeoutTask = Task { [weak self] in
            try? await Task.sleep(for: .seconds(Self.connectTimeout))
            guard !Task.isCancelled else { return }
            await MainActor.run {
                guard let self, self.appState == .connecting else { return }
                self.connection.disconnect()
            }
        }
    }

    private func cancelConnectTimeout() {
        connectTimeoutTask?.cancel()
        connectTimeoutTask = nil
    }

    private func suspendForBackground() {
        guard !manualDisconnect else { return }

        autoConnectingFingerprint = nil
        connection.disconnect()
        server.stop()
        appState = .disconnected
        connectedDeviceName = nil
    }

    // Adds a peer's clipboard text or image to the history, unless it repeats the newest entry.
    // A doorbell tap can deliver the same copy twice: the "updated" push the app received
    // after a background wake, then the "content" answering the tap's request.
    private func recordRemoteClipboard(_ content: String, image: Data? = nil, from sender: Sender) {
        if let newest = clipboardHistory.first, newest.image == image, image != nil || newest.content == content {
            return
        }
        let entry = ClipboardEntry(
            content: content, timestamp: Date(), source: .remote(sender.name), image: image, peer: sender.kind)
        clipboardHistory.insert(entry, at: 0)
        if clipboardHistory.count > 50 {
            clipboardHistory = Array(clipboardHistory.prefix(50))
        }
    }

    // `from` is nil for the main connection. Side sessions were checked as paired on accept.
    private func handleMessage(_ message: TetherMessage, from side: Sender? = nil) {
        // An unpinned peer may only speak the pairing half of the protocol, and only
        // the half its direction allows. Same boundary tetherd enforces.
        if side == nil, !certificateManager.isHostKnown(connection.serverFingerprint),
           !TetherCommand.allowedWhileUnpaired(message.parsedCommand, inbound: connectionIsInbound) {
            return
        }
        let sender = side ?? mainSender

        switch message.parsedCommand {
        // clipboard_set comes from another Tether app (a Mac or iPhone) pushing its clipboard.
        case .clipboardUpdated, .clipboardSet:
            if let content = message.content, !content.isEmpty {
                noteSynced(text: content)
                recordRemoteClipboard(content, from: sender)

                if autoSyncClipboard || sender.isShare {
                    Task { @MainActor in
                        copyToLocalClipboard(content)
                    }
                }
            }

        case .clipboardContent:
            // Empty when the peer's clipboard is empty or holds a password-manager secret.
            if let content = message.content, !content.isEmpty {
                noteSynced(text: content)
                recordRemoteClipboard(content, from: sender)

                // Manual requests ALWAYS write to the pasteboard
                Task { @MainActor in
                    copyToLocalClipboard(content)
                }
            }

        case .clipboardGet:
            answerClipboardRequest()

        case .openUrl:
            if let link = message.content {
                openPeerLink(link)
            }

        // A one-time code shared from the iPhone. With no browser extension vault
        // here, it goes on the clipboard, ready to paste.
        case .newOtp:
            if let code = message.otp, !code.isEmpty {
                noteSynced(text: code)
                let entry = ClipboardEntry(content: code, timestamp: Date(), source: .remote(sender.name), peer: sender.kind)
                clipboardHistory.insert(entry, at: 0)
                if clipboardHistory.count > 50 {
                    clipboardHistory = Array(clipboardHistory.prefix(50))
                }
                copyToLocalClipboard(code)
            }

        case .pairPending:
            // Manual (IP) connections have no Bonjour name; take the daemon's.
            if let name = message.deviceName, !name.isEmpty {
                connectedDeviceName = name
            }
            pairingStatus = "Waiting for approval on your desktop...\n\nRun: tether --accept \(certificateManager.myFingerprint)"

        case .pairRequest:
            if let targetName = message.deviceName {
                connectedDeviceName = targetName
                appState = .pairing
                pairingIsInbound = true
                pairingStatus = "\(targetName) wants to pair with this device."
                showPairingSheet = true
            }

        case .pairAccepted:
            // The peer's user approved. This, not our own tap, is what makes us paired.
            finishPairing()

        case .hello:
            daemonSupportsClipboardImages = message.features?.contains("clipboard_image") ?? false
            daemonCameraPort = message.features?.contains("camera") == true ? message.port : nil
            peerKind = PeerKind(device: message.device)
            // After the hello, so an image clipboard comes back as an image.
            if let pending = pendingClipboardFetch {
                pendingClipboardFetch = nil
                if pending == connection.serverFingerprint {
                    connection.send(.clipboardGet())
                }
            }

        case .fileStatus:
            if let transferId = message.transferId,
               let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
                if message.status == "success" {
                    var transfer = activeTransfers.remove(at: idx)
                    transfer.isComplete = true
                    completedTransfers.insert(transfer, at: 0)
                } else {
                    activeTransfers[idx].failed = true
                    errorMessage = "Your computer could not save \(activeTransfers[idx].filename)."
                }
            }

        case .fileStart:
            guard let transferId = message.transferId,
                  let filename = message.filename,
                  let size = message.size else { break }

            incomingTransfers[transferId] = IncomingTransferBuffer(
                filename: filename,
                expectedSize: size,
                clipboard: message.clipboard,
                sender: sender
            )
            // Clipboard images land in clipboard history, not the Files tab.
            if message.clipboard != nil { break }

            if let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
                activeTransfers[idx].filename = filename
                activeTransfers[idx].direction = .incoming
                activeTransfers[idx].bytesTransferred = 0
            } else {
                activeTransfers.append(FileTransfer(
                    id: transferId,
                    filename: filename,
                    totalSize: size,
                    direction: .incoming
                ))
            }

        case .fileChunk:
            guard let transferId = message.transferId,
                  let data = message.data,
                  let chunkData = Data(base64Encoded: data),
                  var transfer = incomingTransfers[transferId] else { break }

            transfer.data.append(chunkData)
            incomingTransfers[transferId] = transfer

            if let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
                activeTransfers[idx].bytesTransferred = Int64(transfer.data.count)
            }

        case .fileEnd:
            guard let transferId = message.transferId else { break }
            finalizeIncomingTransfer(transferId: transferId)

        case .error:
            if message.message == "unauthorized" {
                // The daemon rejects every command until it has pinned us, so we are
                // not connected no matter what the last state said.
                appState = .pairing
                pairingIsInbound = false
                showPairingSheet = true
                pairingStatus = "Pairing request sent. Waiting for approval...\n\nRun: tether --accept \(certificateManager.myFingerprint)"
            } else {
                errorMessage = message.message ?? "Unknown error from daemon"
            }

        default:
            break
        }
    }

    // Approve a request from a peer that dialled us. This device is the approver
    // here, so the tap is the real decision and the peer is told about it.
    func acceptIncomingPairing() {
        guard connectionIsInbound else { return }
        connection.send(.pairAccepted)
        finishPairing()
    }

    // Reject a request from a peer that dialled us.
    func rejectIncomingPairing() {
        showPairingSheet = false
        pairingStatus = ""
        disconnect()
    }

    // Pin the peer and go live. Reached only once the pairing is real: either the
    // peer sent pair_accepted, or this device approved an inbound request.
    private func finishPairing() {
        let serverFP = connection.serverFingerprint
        guard !serverFP.isEmpty else { return }

        let name = connectedDeviceName ?? "Desktop"
        certificateManager.addKnownHost(fingerprint: serverFP, name: name)

        showPairingSheet = false
        pairingStatus = ""
        appState = .connected
        sendHello()
    }

    // Announce optional features. Sent only once the peer is pinned, since an
    // unpinned daemon answers anything else with "unauthorized".
    private func sendHello() {
        daemonSupportsClipboardImages = false
        daemonCameraPort = nil
        peerKind = .desktop
        connection.send(.hello(features: ["clipboard_image"]))
    }

    // MARK: - Camera

    // Streams the camera to the connected daemon, which shows it as a webcam.
    func startCamera(position: AVCaptureDevice.Position) {
        guard appState == .connected, let port = daemonCameraPort,
              let host = connection.resolvedEndpoint?.host else { return }
        guard let identity = reloadIdentityIfNeeded() else {
            errorMessage = identityErrorMessage
            return
        }
        let fingerprint = connection.serverFingerprint
        Task {
            // Without this, a denied permission surfaces as "Camera unavailable".
            guard await AVCaptureDevice.requestAccess(for: .video) else {
                errorMessage = "Allow camera access for Tether in Settings to stream."
                return
            }
            // The session may have dropped while the permission prompt was up.
            guard appState == .connected, daemonCameraPort == port,
                  connection.serverFingerprint == fingerprint else { return }
            camera.start(host: host, port: port, pinnedFingerprint: fingerprint,
                         identity: identity, position: position)
        }
    }

    private func finalizeIncomingTransfer(transferId: String) {
        guard let buffered = incomingTransfers.removeValue(forKey: transferId) else { return }

        if let kind = buffered.clipboard {
            guard Int64(buffered.data.count) == buffered.expectedSize, PlatformImage(data: buffered.data) != nil else {
                buffered.sender.connection?.send(.fileStatus(transferId: transferId, success: false))
                errorMessage = "Received a damaged clipboard image."
                return
            }
            buffered.sender.connection?.send(.fileStatus(transferId: transferId, success: true))
            noteSynced(image: buffered.data)
            let size = ByteCountFormatter.string(fromByteCount: buffered.expectedSize, countStyle: .file)
            recordRemoteClipboard("Image, \(size)", image: buffered.data, from: buffered.sender)
            // "content" answers a manual request, so it always writes, like clipboard_content.
            if kind == "content" || autoSyncClipboard || buffered.sender.isShare {
                Task { @MainActor in
                    copyImageToLocalClipboard(buffered.data)
                }
            }
            return
        }

        do {
            guard Int64(buffered.data.count) == buffered.expectedSize else {
                throw CocoaError(.fileReadCorruptFile)
            }

            let destination = try ReceivedFiles.save(buffered.data, as: buffered.filename)
            buffered.sender.connection?.send(.fileStatus(transferId: transferId, success: true))

            if let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
                var transfer = activeTransfers.remove(at: idx)
                transfer.bytesTransferred = Int64(buffered.data.count)
                transfer.isComplete = true
                transfer.savedURL = destination
                completedTransfers.insert(transfer, at: 0)
                selectedTab = .files
            }
        } catch {
            // Report failures too, or the sender waits on the transfer forever.
            buffered.sender.connection?.send(.fileStatus(transferId: transferId, success: false))
            if let idx = activeTransfers.firstIndex(where: { $0.id == transferId }) {
                activeTransfers[idx].failed = true
            }
            errorMessage = "Failed to save incoming file: \(error.localizedDescription)"
        }
    }
}

#if DEBUG
extension TetherViewModel {
    static var previewMock: TetherViewModel {
        let vm = TetherViewModel()
        vm.appState = .connected
        vm.connectedDeviceName = "Arch btw Linux"
        
        vm.clipboardHistory = [
            ClipboardEntry(content: "https://developer.apple.com/app-store/connect/", timestamp: Date(), source: .remote(vm.connectedDeviceName!)),
            ClipboardEntry(content: "func buildAwesomeApp() async throws -> Success", timestamp: Date().addingTimeInterval(-300), source: .local("iPhone")),
            ClipboardEntry(content: "Meeting notes:\n- Review App Store designs\n- Approve new icon\n- Push v1.0", timestamp: Date().addingTimeInterval(-3600), source: .remote(vm.connectedDeviceName!)),
            ClipboardEntry(content: "9A1B-2C3D-4E5F-6G7H", timestamp: Date().addingTimeInterval(-86400), source: .local("iPhone"))
        ]
        
        vm.activeTransfers = [
            FileTransfer(id: "1", filename: "App_Store_Assets.zip", totalSize: 24_500_000, direction: .outgoing, bytesTransferred: 18_200_000, isComplete: false)
        ]
        
        vm.completedTransfers = [
            FileTransfer(id: "2", filename: "Final_Designs.pdf", totalSize: 4_200_000, direction: .incoming, bytesTransferred: 4_200_000, isComplete: true),
            FileTransfer(id: "3", filename: "architecture_diagram.png", totalSize: 1_200_000, direction: .outgoing, bytesTransferred: 1_200_000, isComplete: true),
            FileTransfer(id: "4", filename: "auth_keys.pem", totalSize: 4_000, direction: .incoming, bytesTransferred: 4_000, isComplete: true)
        ]
        
        return vm
    }
}
#endif
