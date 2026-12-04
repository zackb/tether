//
//  ShareSender.swift
//  TetherFramework
//
//  Bootstraps a fresh mTLS connection from the Share Extension context,
//  sends a SharePayload to a paired tetherd daemon, and disconnects.
//
//  Design constraints:
//  - The Share Extension process is short-lived with no pre-existing connection.
//  - We connect on-demand to the chosen paired host, using the endpoint the main
//    app last reached it at (HostEndpointStore, in the shared App Group UserDefaults).
//  - We do NOT run BonjourDiscovery; instead we connect directly to the stored
//    IP/port, or the host's Bonjour service name.
//

import Foundation
import Network

/// Errors that can occur during a share send operation.
public enum ShareSenderError: LocalizedError {
    case notPaired
    case noKnownHost
    case wrongHost
    case identityUnavailable
    case connectionFailed(String)
    case timeout
    case fileTransferFailed(String)
    case clipboardImageUnsupported

    public var errorDescription: String? {
        switch self {
        case .notPaired:
            return "This device is not paired with a Tether host. Open the Tether app to pair first."
        case .noKnownHost:
            return "No Tether host found. Open the Tether app and connect to your desktop first."
        case .wrongHost:
            return "A different device answered at that address. Open the Tether app and reconnect to this device first."
        case .identityUnavailable:
            return "TLS identity unavailable. Open the Tether app to initialize it."
        case .connectionFailed(let msg):
            return "Connection failed: \(msg)"
        case .timeout:
            return "Connection timed out. Make sure tetherd is running on your desktop."
        case .fileTransferFailed(let msg):
            return "File transfer failed: \(msg)"
        case .clipboardImageUnsupported:
            return "Update Tether on your computer to copy images."
        }
    }
}

/// Async helper used by the Share Extension to send a payload to tetherd.
///
/// Usage:
/// ```swift
/// let result = await ShareSender.send(.clipboard("Hello, world!"))
/// ```
public actor ShareSender {
    private static let serviceType = "_tether._tcp"
    private static let serviceDomain = "local."

    // Chunk size for file transfers (48 KB raw → ~64 KB base64).
    private static let fileChunkSize = 48 * 1024

    // Maximum seconds to wait for the connection to become ready.
    private static let connectionTimeoutSeconds: Double = 8

    /// Send a `SharePayload` to a paired tetherd daemon.
    ///
    /// - Parameters:
    ///   - payload: The content to send.
    ///   - fingerprint: The host to send to; nil picks the default target.
    /// - Returns: `Result<Void, Error>` — success or a descriptive error.
    public static func send(_ payload: SharePayload, to fingerprint: String? = nil) async -> Result<Void, Error> {
        let connection: TetherConnection
        switch await connect(to: fingerprint) {
        case .success(let conn):
            connection = conn
        case .failure(let error):
            return .failure(error)
        }

        let sendResult: Result<Void, Error>
        switch payload {
        case .clipboard(let text):
            connection.send(.clipboardSet(text))
            // Give the message time to flush before disconnecting
            try? await Task.sleep(for: .milliseconds(300))
            sendResult = .success(())

        case .openUrl(let url):
            connection.send(.openUrl(url))
            try? await Task.sleep(for: .milliseconds(300))
            sendResult = .success(())

        case .otp(let code, let source):
            connection.send(.newOtp(code, source: source))
            try? await Task.sleep(for: .milliseconds(300))
            sendResult = .success(())

        case .file(let data, let filename):
            sendResult = await sendFile(data: data, filename: filename, via: connection)

        case .clipboardImage(let png):
            // An old daemon would save the image to Downloads instead.
            if !(await daemonSupportsClipboardImages(via: connection)) {
                sendResult = .failure(ShareSenderError.clipboardImageUnsupported)
            } else if png.count > 32 * 1024 * 1024 { // same cap the daemon enforces
                sendResult = .failure(ShareSenderError.fileTransferFailed("Image is too large (32 MB max)."))
            } else {
                sendResult = await sendFile(data: png, filename: "clipboard.png", clipboard: "set", via: connection)
            }
        }

        connection.disconnect()
        return sendResult
    }

    /// Send several files in one share as a batch, reusing a single mTLS
    /// connection instead of reconnecting per file — matters given the
    /// Share Extension's tight time/memory budget for multi-item shares.
    ///
    /// - Parameters:
    ///   - files: The files to send, in order.
    ///   - fingerprint: The host to send to; nil picks the default target.
    ///   - onProgress: Called after each file finishes (successfully or not)
    ///     with `(completedCount, total)`.
    /// - Returns: One `Result` per input file, in the same order.
    public static func sendFiles(
        _ files: [(data: Data, filename: String)],
        to fingerprint: String? = nil,
        onProgress: (@Sendable (Int, Int) -> Void)? = nil
    ) async -> [Result<Void, Error>] {
        let connection: TetherConnection
        switch await connect(to: fingerprint) {
        case .success(let conn):
            connection = conn
        case .failure(let error):
            return files.map { _ in .failure(error) }
        }

        var results: [Result<Void, Error>] = []
        results.reserveCapacity(files.count)
        for file in files {
            let result = await sendFile(data: file.data, filename: file.filename, via: connection)
            results.append(result)
            onProgress?(results.count, files.count)
        }

        connection.disconnect()
        return results
    }

    // MARK: - Private — Connection

    /// Bootstraps a fresh mTLS connection to a paired tetherd host.
    /// Shared by `send(_:to:)` and `sendFiles(_:to:onProgress:)` so multi-file
    /// shares only pay the connect/handshake cost once.
    private static func connect(to requested: String?) async -> Result<TetherConnection, Error> {
        // 1. Initialize certificate manager (reads from shared Keychain + UserDefaults)
        let certManager = CertificateManager()
        certManager.initialize()

        guard let identity = certManager.getIdentity() else {
            return .failure(ShareSenderError.identityUnavailable)
        }

        // 2. Determine the target fingerprint
        let store = HostEndpointStore()
        guard let targetFingerprint = requested ?? defaultTarget(store: store, certManager: certManager),
              certManager.isHostKnown(targetFingerprint) else {
            return .failure(ShareSenderError.noKnownHost)
        }

        // 3. Resolve endpoint — prefer direct IP/Port bypass to avoid Local Network Privacy limits in the extension
        let endpoint: NWEndpoint
        if let direct = store.endpoint(for: targetFingerprint),
           let port = NWEndpoint.Port(rawValue: direct.port) {
            endpoint = NWEndpoint.hostPort(host: .init(direct.host), port: port)
        } else if let serviceName = store.serviceName(for: targetFingerprint) {
            endpoint = NWEndpoint.service(
                name: serviceName,
                type: serviceType,
                domain: serviceDomain,
                interface: nil
            )
        } else {
            return .failure(ShareSenderError.noKnownHost)
        }

        // 4. Connect
        let connection = TetherConnection()
        do {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
                var resumed = false

                connection.onStateChange = { state in
                    guard !resumed else { return }
                    switch state {
                    case .connected:
                        resumed = true
                        continuation.resume()
                    case .failed(let msg):
                        resumed = true
                        continuation.resume(throwing: ShareSenderError.connectionFailed(msg))
                    default:
                        break
                    }
                }

                connection.connect(to: endpoint, identity: identity)

                // Timeout guard
                Task {
                    try? await Task.sleep(for: .seconds(connectionTimeoutSeconds))
                    if !resumed {
                        resumed = true
                        connection.disconnect()
                        continuation.resume(throwing: ShareSenderError.timeout)
                    }
                }
            }
        } catch {
            return .failure(error)
        }

        // 5. A stale address can reach a different paired device; never send there.
        guard connection.serverFingerprint == targetFingerprint else {
            connection.disconnect()
            return .failure(ShareSenderError.wrongHost)
        }

        store.lastShareTarget = targetFingerprint
        return .success(connection)
    }

    // The extension's last choice, then the main app's last host, then the most recent.
    private static func defaultTarget(store: HostEndpointStore, certManager: CertificateManager) -> String? {
        let targets = store.targets().map(\.fingerprint)
        if let last = store.lastShareTarget, targets.contains(last) { return last }
        if let last = certManager.lastConnectedFingerprint, targets.contains(last) { return last }
        return targets.first
    }

    // MARK: - Private — File Transfer

    /// Whether the daemon answers `hello` with `clipboard_image`. Old daemons
    /// reply "OK", which never decodes as `hello`, so they time out to false.
    private static func daemonSupportsClipboardImages(via connection: TetherConnection) async -> Bool {
        await withCheckedContinuation { continuation in
            var resumed = false

            connection.onMessage = { message in
                guard !resumed, message.parsedCommand == .hello else { return }
                resumed = true
                continuation.resume(returning: message.features?.contains("clipboard_image") ?? false)
            }
            connection.send(.hello(features: ["clipboard_image"]))

            Task {
                try? await Task.sleep(for: .seconds(3))
                if !resumed {
                    resumed = true
                    continuation.resume(returning: false)
                }
            }
        }
    }

    private static func sendFile(
        data fileData: Data,
        filename: String,
        clipboard: String? = nil,
        via connection: TetherConnection
    ) async -> Result<Void, Error> {
        let transferId = UUID().uuidString
        let totalSize = Int64(fileData.count)

        // Listen for file_status confirmation
        let statusResult: Result<Void, Error> = await withCheckedContinuation { continuation in
            var resumed = false

            connection.onMessage = { message in
                guard !resumed else { return }
                switch message.parsedCommand {
                case .fileStatus:
                    guard message.transferId == transferId else { break }
                    resumed = true
                    if message.status == "success" {
                        continuation.resume(returning: .success(()))
                    } else {
                        continuation.resume(returning: .failure(ShareSenderError.fileTransferFailed("Your computer could not save \(filename).")))
                    }
                case .error:
                    resumed = true
                    let msg = message.message ?? "Unknown error from daemon"
                    continuation.resume(returning: .failure(ShareSenderError.fileTransferFailed(msg)))
                default:
                    break
                }
            }

            // Send file_start
            connection.send(.fileStart(filename: filename, size: totalSize, transferId: transferId, clipboard: clipboard))

            // Stream chunks
            Task {
                var offset = 0
                var chunkIndex = 0
                while offset < fileData.count {
                    let end = min(offset + fileChunkSize, fileData.count)
                    let chunk = fileData[offset..<end]
                    let base64 = chunk.base64EncodedString()

                    connection.send(.fileChunk(transferId: transferId, chunkIndex: chunkIndex, data: base64))
                    offset = end
                    chunkIndex += 1
                    try? await Task.sleep(for: .milliseconds(10))
                }

                // Send file_end
                connection.send(.fileEnd(transferId: transferId))

                // Timeout for file_status
                try? await Task.sleep(for: .seconds(30))
                if !resumed {
                    resumed = true
                    continuation.resume(returning: .failure(ShareSenderError.timeout))
                }
            }
        }

        return statusResult
    }
}

// MARK: - Host Endpoints

extension ShareSender {
    /// Paired hosts the extension can send to, most recently connected first.
    public static func availableTargets() -> [ShareTarget] {
        HostEndpointStore().targets()
    }

    /// The host the extension last sent to, if any.
    public static var lastShareTarget: String? {
        HostEndpointStore().lastShareTarget
    }

    /// Called by the main app whenever it connects to a host, so the Share Extension
    /// can later resolve the Bonjour service name without running its own discovery.
    public static func persistServiceName(_ name: String, fingerprint: String) {
        HostEndpointStore().persistServiceName(name, fingerprint: fingerprint)
    }

    /// Called by the main app once the connection is established to cache the
    /// direct IP and Port, allowing the Share Extension to bypass Bonjour entirely.
    public static func persistEndpoint(fingerprint: String, host: String, port: UInt16) {
        HostEndpointStore().persistEndpoint(fingerprint: fingerprint, host: host, port: port)
    }

    /// The endpoint a connection to `fingerprint` last resolved to, if one was cached.
    public static func endpoint(for fingerprint: String) -> (host: String, port: UInt16)? {
        HostEndpointStore().endpoint(for: fingerprint)
    }

    /// The most recently used cached endpoint of any host.
    public static func mostRecentEndpoint() -> (host: String, port: UInt16)? {
        let store = HostEndpointStore()
        return store.targets().lazy.compactMap { store.endpoint(for: $0.fingerprint) }.first
    }

    /// Drop the stored endpoint of an unpaired host.
    public static func forgetEndpoint(fingerprint: String) {
        HostEndpointStore().forget(fingerprint: fingerprint)
    }
}
