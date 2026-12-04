//
//  HostEndpointStore.swift
//  TetherFramework
//
//  Remembers how to reach every paired host, keyed by certificate fingerprint,
//  so the Share Extension can send to any of them without running discovery.
//  Lives in the shared App Group UserDefaults; the main app writes, the
//  extension reads.
//

import Foundation

/// A paired host the Share Extension can send to.
public struct ShareTarget: Identifiable, Hashable, Sendable {
    public let fingerprint: String
    public let name: String

    public var id: String { fingerprint }

    public init(fingerprint: String, name: String) {
        self.fingerprint = fingerprint
        self.name = name
    }
}

/// How a host was last reached.
struct KnownEndpoint: Codable, Equatable {
    var host: String?
    var port: UInt16?
    var serviceName: String?
    var lastConnected: Date
}

struct HostEndpointStore {
    static let endpointsKey = "TetherHostEndpoints"
    static let lastShareTargetKey = "TetherLastShareTarget"

    // Single-host keys written before per-host endpoints; read once to migrate.
    static let legacyHostKey = "TetherLastHost"
    static let legacyPortKey = "TetherLastPort"
    static let legacyServiceNameKey = "TetherLastServiceName"

    let defaults: UserDefaults

    init(defaults: UserDefaults = UserDefaults(suiteName: CertificateManager.appGroupID) ?? .standard) {
        self.defaults = defaults
    }

    // MARK: - Reads

    func endpoints() -> [String: KnownEndpoint] {
        if let data = defaults.data(forKey: Self.endpointsKey),
           let map = try? JSONDecoder().decode([String: KnownEndpoint].self, from: data) {
            return map
        }
        return migrateLegacy()
    }

    /// The direct address `fingerprint` was last reached at, if it is usable.
    func endpoint(for fingerprint: String) -> (host: String, port: UInt16)? {
        guard let entry = endpoints()[fingerprint],
              let host = entry.host, !host.isEmpty,
              let port = entry.port, port > 0 else { return nil }
        return (host, port)
    }

    func serviceName(for fingerprint: String) -> String? {
        guard let name = endpoints()[fingerprint]?.serviceName, !name.isEmpty else { return nil }
        return name
    }

    /// Paired hosts with a stored endpoint, most recently connected first.
    func targets() -> [ShareTarget] {
        let known = CertificateManager.storedKnownHosts(in: defaults)
        return endpoints()
            .filter { known[$0.key] != nil }
            .sorted { $0.value.lastConnected > $1.value.lastConnected }
            .map { ShareTarget(fingerprint: $0.key, name: known[$0.key] ?? $0.key) }
    }

    var lastShareTarget: String? {
        get { defaults.string(forKey: Self.lastShareTargetKey) }
        nonmutating set { defaults.set(newValue, forKey: Self.lastShareTargetKey) }
    }

    // MARK: - Writes

    func persistEndpoint(fingerprint: String, host: String, port: UInt16) {
        guard !fingerprint.isEmpty else { return }
        update(fingerprint) {
            $0.host = host
            $0.port = port
            $0.lastConnected = Date()
        }
    }

    func persistServiceName(_ name: String, fingerprint: String) {
        guard !fingerprint.isEmpty else { return }
        update(fingerprint) { $0.serviceName = name }
    }

    func forget(fingerprint: String) {
        var map = endpoints()
        map.removeValue(forKey: fingerprint)
        save(map)
        if lastShareTarget == fingerprint {
            lastShareTarget = nil
        }
    }

    // MARK: - Private

    private func update(_ fingerprint: String, _ change: (inout KnownEndpoint) -> Void) {
        var map = endpoints()
        var entry = map[fingerprint] ?? KnownEndpoint(lastConnected: Date())
        change(&entry)
        map[fingerprint] = entry
        save(map)
    }

    private func save(_ map: [String: KnownEndpoint]) {
        if let data = try? JSONEncoder().encode(map) {
            defaults.set(data, forKey: Self.endpointsKey)
        }
    }

    // Seed the map from the single last-host keys, attributed to the last
    // connected fingerprint, so an upgrade keeps sharing to the same host.
    private func migrateLegacy() -> [String: KnownEndpoint] {
        guard let fingerprint = defaults.string(forKey: CertificateManager.lastConnectedFingerprintKey),
              !fingerprint.isEmpty else { return [:] }

        let host = defaults.string(forKey: Self.legacyHostKey).flatMap { $0.isEmpty ? nil : $0 }
        let portInt = defaults.object(forKey: Self.legacyPortKey) as? Int
        let port = portInt.flatMap { (1...Int(UInt16.max)).contains($0) ? UInt16($0) : nil }
        let serviceName = defaults.string(forKey: Self.legacyServiceNameKey).flatMap { $0.isEmpty ? nil : $0 }
        guard host != nil || serviceName != nil else { return [:] }

        let map = [fingerprint: KnownEndpoint(
            host: host, port: port, serviceName: serviceName, lastConnected: Date()
        )]
        save(map)
        for key in [Self.legacyHostKey, Self.legacyPortKey, Self.legacyServiceNameKey] {
            defaults.removeObject(forKey: key)
        }
        return map
    }
}
