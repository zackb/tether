//
//  ShareSenderTests.swift
//  TetherFrameworkTests
//

import Foundation
import Testing
@testable import TetherFramework

struct ShareSenderTests {
    private let suiteName = "TetherTests.\(UUID().uuidString)"
    private var defaults: UserDefaults { UserDefaults(suiteName: suiteName)! }

    private func makeStore(knownHosts: [String: String] = [:]) -> HostEndpointStore {
        let defaults = self.defaults
        defaults.removePersistentDomain(forName: suiteName)
        defaults.set(try! JSONEncoder().encode(knownHosts), forKey: CertificateManager.knownHostsKey)
        return HostEndpointStore(defaults: defaults)
    }

    // The main app reconnects to this endpoint when discovery finds nothing, so a
    // persisted host must come back as the same host and port.
    @Test func endpointRoundTrips() {
        let store = makeStore()
        store.persistEndpoint(fingerprint: "aa", host: "100.101.102.103", port: 5134)
        let endpoint = store.endpoint(for: "aa")
        #expect(endpoint?.host == "100.101.102.103")
        #expect(endpoint?.port == 5134)

        store.persistEndpoint(fingerprint: "aa", host: "", port: 5134)
        #expect(store.endpoint(for: "aa") == nil)

        store.persistEndpoint(fingerprint: "aa", host: "10.0.0.1", port: 0)
        #expect(store.endpoint(for: "aa") == nil)
    }

    @Test func hostsKeepIndependentEndpoints() {
        let store = makeStore()
        store.persistEndpoint(fingerprint: "aa", host: "10.0.0.1", port: 5134)
        store.persistServiceName("desk", fingerprint: "aa")
        store.persistEndpoint(fingerprint: "bb", host: "10.0.0.2", port: 6000)

        #expect(store.endpoint(for: "aa")?.host == "10.0.0.1")
        #expect(store.serviceName(for: "aa") == "desk")
        #expect(store.endpoint(for: "bb")?.host == "10.0.0.2")
        #expect(store.endpoint(for: "bb")?.port == 6000)
        #expect(store.serviceName(for: "bb") == nil)
    }

    // Only paired hosts are offered, newest connection first.
    @Test func targetsArePairedAndMostRecentFirst() {
        let store = makeStore(knownHosts: ["aa": "Desk", "bb": "Laptop"])
        store.persistEndpoint(fingerprint: "aa", host: "10.0.0.1", port: 5134)
        store.persistEndpoint(fingerprint: "cc", host: "10.0.0.3", port: 5134)
        store.persistEndpoint(fingerprint: "bb", host: "10.0.0.2", port: 5134)

        #expect(store.targets() == [
            ShareTarget(fingerprint: "bb", name: "Laptop"),
            ShareTarget(fingerprint: "aa", name: "Desk"),
        ])
    }

    @Test func forgetRemovesEndpointAndLastTarget() {
        let store = makeStore(knownHosts: ["aa": "Desk"])
        store.persistEndpoint(fingerprint: "aa", host: "10.0.0.1", port: 5134)
        store.lastShareTarget = "aa"

        store.forget(fingerprint: "aa")
        #expect(store.endpoint(for: "aa") == nil)
        #expect(store.targets().isEmpty)
        #expect(store.lastShareTarget == nil)
    }

    // An upgrade from the single last-host keys keeps sharing to that host.
    @Test func migratesLegacySingleHost() {
        let store = makeStore(knownHosts: ["aa": "Desk"])
        defaults.set("aa", forKey: CertificateManager.lastConnectedFingerprintKey)
        defaults.set("10.0.0.1", forKey: HostEndpointStore.legacyHostKey)
        defaults.set(5134, forKey: HostEndpointStore.legacyPortKey)
        defaults.set("desk", forKey: HostEndpointStore.legacyServiceNameKey)

        #expect(store.endpoints().count == 1)
        #expect(store.endpoint(for: "aa")?.host == "10.0.0.1")
        #expect(store.endpoint(for: "aa")?.port == 5134)
        #expect(store.serviceName(for: "aa") == "desk")
        #expect(defaults.string(forKey: HostEndpointStore.legacyHostKey) == nil)
    }

    @Test func legacyMigrationNeedsAFingerprint() {
        let store = makeStore()
        defaults.set("10.0.0.1", forKey: HostEndpointStore.legacyHostKey)
        defaults.set(5134, forKey: HostEndpointStore.legacyPortKey)
        #expect(store.endpoints().isEmpty)
    }
}
