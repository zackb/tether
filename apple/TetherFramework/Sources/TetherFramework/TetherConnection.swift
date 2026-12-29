//
//  TetherConnection.swift
//  TetherFramework
//
//  NWConnection-based TCP + TLS client with mTLS client-certificate
//  authentication for communicating with the tetherd daemon.
//

import Foundation
import Network
import Security

// Connection state exposed to the UI.
public enum ConnectionState: Sendable, Equatable {
    case disconnected
    case connecting
    case connected(isInbound: Bool)
    case failed(String)
}

// Manages a single TCP+TLS connection to a `tetherd` instance.
//
// Uses `Network.framework` (`NWConnection`) with custom TLS options that:
// - Present our self-signed client certificate for mTLS.
// - Accept any server certificate (the daemon also uses self-signed certs).
// - Capture the server's SHA-256 fingerprint during the TLS handshake.
@Observable
public final class TetherConnection {
    // Current connection state.
    public private(set) var state: ConnectionState = .disconnected

    // The server's TLS certificate fingerprint, captured during handshake.
    public private(set) var serverFingerprint: String = ""

    // The actual resolved IP and Port of the active connection, if available.
    public var resolvedEndpoint: (host: String, port: UInt16)? {
        guard let endpoint = connection?.currentPath?.remoteEndpoint else { return nil }
        if case .hostPort(let host, let port) = endpoint {
            return ("\(host)", port.rawValue)
        }
        return nil
    }

    private var connection: NWConnection?
    private var receiveBuffer = Data()
    private var receiveScanned = 0

    // Callback invoked on the main queue for each decoded message.
    public var onMessage: ((TetherMessage) -> Void)?

    // Callback invoked when the connection state changes.
    public var onStateChange: ((ConnectionState) -> Void)?

    public init() {}

    // MARK: - Public API

    // Connect to a discovered tetherd endpoint using mTLS.
    //
    // - Parameters:
    //   - endpoint: The Bonjour or direct `NWEndpoint` to connect to.
    //   - identity: The client's `SecIdentity` for mTLS authentication.
    public func connect(to endpoint: NWEndpoint, identity: SecIdentity) {
        teardown()

        // Accept any server certificate (daemon uses self-signed)
        // and capture the server's fingerprint.
        let params = Self.tlsParameters(identity: identity) { [weak self] fingerprint in
            self?.serverFingerprint = fingerprint
            return true
        }

        let conn = NWConnection(to: endpoint, using: params)

        conn.stateUpdateHandler = { [weak self] nwState in
            self?.handleStateUpdate(nwState)
        }

        conn.start(queue: .main)
        self.connection = conn
        updateState(.connecting)
    }

    // Connect directly to a host:port (for manual connection).
    public func connect(host: String, port: UInt16, identity: SecIdentity) {
        let endpoint = NWEndpoint.hostPort(
            host: NWEndpoint.Host(host),
            port: NWEndpoint.Port(rawValue: port)!
        )
        connect(to: endpoint, identity: identity)
    }

    // Accept a pre-established incoming connection from `TetherServer`.
    //
    // - Parameters:
    //   - connection: The `NWConnection` already established and in `.ready` state.
    //   - fingerprint: The verified TLS fingerprint of the incoming client.
    public func accept(incomingConnection conn: NWConnection, fingerprint: String) {
        teardown()
        self.serverFingerprint = fingerprint
        self.connection = conn

        // Re-bind the state update handler for the accepted connection
        conn.stateUpdateHandler = { [weak self] nwState in
            self?.handleStateUpdate(nwState)
        }

        // It's already ready, so we just jump straight to receiving
        updateState(.connected(isInbound: true))
        startReceiving()
    }

    // Disconnect and tear down the connection.
    public func disconnect() {
        teardown()
        updateState(.disconnected)
    }

    // Drop the socket without announcing a state.
    private func teardown() {
        if let conn = connection {
            conn.stateUpdateHandler = nil
            conn.cancel()
        }
        connection = nil
        receiveBuffer = Data()
        receiveScanned = 0
        serverFingerprint = ""
    }

    // Send a protocol message to the daemon.
    public func send(_ message: TetherMessage) {
        guard let conn = connection else { return }

        if case .connected = state {
            do {
                let data = try TetherProtocol.encode(message)
                conn.send(content: data, completion: .contentProcessed { error in
                    if let error {
                        print("TetherConnection: Send error: \(error)")
                    }
                })
            } catch {
                print("TetherConnection: Encode error: \(error)")
            }
        }
    }

    // MARK: - Private — State

    private func updateState(_ newState: ConnectionState) {
        state = newState
        onStateChange?(newState)
    }

    private func handleStateUpdate(_ nwState: NWConnection.State) {
        switch nwState {
        case .ready:
            // Since `handleStateUpdate` is only bound for outbound connections
            // (inbound re-binds but already transitions manually in accept),
            // if this fires we assume it's outbound.
            updateState(.connected(isInbound: false))
            startReceiving()
        case .waiting(let error):
            print("TetherConnection: Waiting: \(error)")
        case .failed(let error):
            // A live session that drops (peer closed its app) is a disconnect, not a failed dial.
            if case .connected = state {
                updateState(.disconnected)
            } else {
                updateState(.failed(error.localizedDescription))
            }
        case .cancelled:
            updateState(.disconnected)
        case .preparing:
            updateState(.connecting)
        default:
            break
        }
    }

    // MARK: - Private — Receive Loop

    private func startReceiving() {
        guard let conn = connection else { return }

        conn.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] content, _, isComplete, error in
            guard let self else { return }

            if let data = content, !data.isEmpty {
                self.receiveBuffer.append(data)
                let messages = TetherProtocol.decode(buffer: &self.receiveBuffer, scanned: &self.receiveScanned)
                for msg in messages {
                    self.onMessage?(msg)
                }
            }

            // The receive loop runs only once connected, so an error here (such as
            // ECONNRESET when the peer's app closes) means the peer went away. Tearing
            // down also stops a late .failed from the socket reaching the UI as an error.
            if let error {
                print("TetherConnection: Receive error: \(error)")
                self.disconnect()
                return
            }

            if isComplete {
                self.disconnect()
                return
            }

            // Continue the receive loop
            self.startReceiving()
        }
    }

    // MARK: - TLS

    // TLS parameters presenting our client certificate for mTLS. `verify` gets the
    // server's SHA-256 fingerprint ("" if it has none) on the main queue and decides
    // whether to trust it.
    static func tlsParameters(identity: SecIdentity, verify: @escaping (String) -> Bool) -> NWParameters {
        let tlsOptions = NWProtocolTLS.Options()
        let secOptions = tlsOptions.securityProtocolOptions

        sec_protocol_options_set_local_identity(secOptions, sec_identity_create(identity)!)

        // TLS 1.2 only to ensure stability with the daemon's OpenSSL configuration
        sec_protocol_options_set_min_tls_protocol_version(secOptions, .TLSv12)
        sec_protocol_options_set_max_tls_protocol_version(secOptions, .TLSv12)

        sec_protocol_options_set_verify_block(secOptions, { _, trust, completion in
            let secTrust = sec_trust_copy_ref(trust).takeRetainedValue()
            var fingerprint = ""
            if let certChain = SecTrustCopyCertificateChain(secTrust) as? [SecCertificate],
               let serverCert = certChain.first
            {
                fingerprint = CertificateManager.fingerprint(ofCertificate: serverCert)
            }
            completion(verify(fingerprint))
        }, .main)

        let params = NWParameters(tls: tlsOptions, tcp: .init())
        params.includePeerToPeer = true
        return params
    }
}
