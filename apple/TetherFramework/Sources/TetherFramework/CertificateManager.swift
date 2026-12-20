//
//  CertificateManager.swift
//  TetherFramework
//
//  Self-signed X.509 certificate generation, Keychain identity management,
//  and SHA-256 fingerprint computation — all in pure Swift (no OpenSSL).
//
//  Shared between the main app and the Share Extension via a common
//  App Group (group.net.jeedup.Tether) and Keychain access group.
//

import Foundation
import Security
import CryptoKit
import os

#if canImport(UIKit)
import UIKit
#endif

// Manages the app's TLS identity (self-signed RSA cert + private key)
// and the set of known remote host fingerprints.
//
// All Keychain items are stored in the shared access group so both the
// main app and the Share Extension can read them. Every query sets
// kSecUseDataProtectionKeychain: macOS otherwise uses the legacy file keychain,
// which ignores access groups. iOS always behaves this way.
// All UserDefaults are stored in the shared App Group suite.
@Observable
public final class CertificateManager {
    // Shared App Group identifier — must match both targets' entitlements.
    public static let appGroupID = "group.net.jeedup.Tether"

    // The Keychain access group entitlement uses $(AppIdentifierPrefix), which
    // the OS expands to your Team ID at runtime (e.g. "ABCDE12345.net.jeedup.Tether").
    // We resolve it dynamically so the correct string is used in both development
    // and TestFlight/App Store builds. Hardcoding would break distribution builds.
    //
    // Only a resolved group is cached. While the phone is locked the probe may be
    // unreadable (older installs stored it WhenUnlocked), and a guessed group would
    // leave the identity unloadable for the rest of the process.
    private static func resolveAccessGroup() -> (group: String?, status: OSStatus) {
        accessGroupLock.lock()
        defer { accessGroupLock.unlock() }
        if let cachedAccessGroup { return (cachedAccessGroup, errSecSuccess) }

        let probeQuery: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecUseDataProtectionKeychain as String: true,
            kSecAttrService as String: probeService,
        ]
        var item: CFTypeRef?
        var lookup = probeQuery
        lookup[kSecReturnAttributes as String] = true
        let status = SecItemCopyMatching(lookup as CFDictionary, &item)
        switch status {
        case errSecSuccess:
            guard let attrs = item as? [String: Any],
                  let group = attrs[kSecAttrAccessGroup as String] as? String
            else { return (nil, errSecInternalError) }
            // Let a probe from an older install be read while locked from now on.
            if (attrs[kSecAttrAccessible as String] as? String) != (kSecAttrAccessibleAfterFirstUnlock as String) {
                let update = [kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlock]
                SecItemUpdate(probeQuery as CFDictionary, update as CFDictionary)
            }
            cachedAccessGroup = group
            return (group, status)
        case errSecItemNotFound:
            var addQuery = probeQuery
            addQuery[kSecAttrAccount as String] = "probe"
            addQuery[kSecValueData as String] = Data([0])
            addQuery[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlock
            addQuery[kSecReturnAttributes as String] = true
            var addResult: CFTypeRef?
            let addStatus = SecItemAdd(addQuery as CFDictionary, &addResult)
            guard addStatus == errSecSuccess,
                  let attrs = addResult as? [String: Any],
                  let group = attrs[kSecAttrAccessGroup as String] as? String
            else { return (nil, addStatus) }
            cachedAccessGroup = group
            return (group, addStatus)
        default:
            return (nil, status)
        }
    }

    private static let probeService = "net.jeedup.Tether.__groupProbe"
    private static var cachedAccessGroup: String?
    private static let accessGroupLock = NSLock()

    // What to do with the result of looking up our identity.
    enum BootstrapAction: Equatable {
        case use
        case generate
        case fail
    }

    // Only a keychain that answered "no such item" means first launch. Any other failure,
    // such as a locked device, must not mint a new identity: that would change our
    // fingerprint and break every pairing.
    static func bootstrapAction(lookupStatus: OSStatus, accessGroupResolved: Bool, found: Bool) -> BootstrapAction {
        guard accessGroupResolved else { return .fail }
        switch lookupStatus {
        case errSecSuccess: return found ? .use : .generate
        case errSecItemNotFound: return .generate
        default: return .fail
        }
    }

    private static let keyTag = "net.jeedup.Tether.key"
    private static let certLabel = "net.jeedup.Tether.cert"
    private static let certCommonName = "Tether-iOS"
    static let knownHostsKey = "TetherKnownHosts"
    private static let localDeviceNameKey = "TetherLocalDeviceName"
    static let lastConnectedFingerprintKey = "TetherLastConnectedFingerprint"

    // Shared UserDefaults suite backed by the App Group container.
    private static var sharedDefaults: UserDefaults {
        UserDefaults(suiteName: appGroupID) ?? .standard
    }

    // SHA-256 fingerprint of our own certificate (lowercase hex, no separators).
    public private(set) var myFingerprint: String = ""

    // Step and OSStatus of the last identity bootstrap failure, for diagnostics.
    public private(set) var lastIdentityError: String?

    // Map of known host fingerprints → device name.
    public private(set) var knownHosts: [String: String] = [:]

    // The fingerprint of the host we most recently connected to.
    public var lastConnectedFingerprint: String? {
        didSet {
            Self.sharedDefaults.set(lastConnectedFingerprint, forKey: Self.lastConnectedFingerprintKey)
        }
    }

    // Name of this device as presented to others.
    public var localDeviceName: String = "" {
        didSet {
            Self.sharedDefaults.set(localDeviceName, forKey: Self.localDeviceNameKey)
        }
    }

    // The `SecIdentity` used for mTLS client authentication.
    private var identity: SecIdentity?

    @ObservationIgnored private let logger = Logger(subsystem: "net.jeedup.Tether", category: "identity")

    public init() {}

    // MARK: - Initialization

    // Load or create the TLS identity and populate known hosts.
    // An identity already loaded is kept; calling again only refreshes the stored settings.
    public func initialize() {
        loadKnownHosts()
        loadLocalDeviceName()
        lastConnectedFingerprint = Self.sharedDefaults.string(forKey: Self.lastConnectedFingerprintKey)
        reloadIdentityIfNeeded()
    }

    // Load the identity if it is not loaded yet, such as after a launch while the
    // keychain was locked. Returns whether an identity is now available.
    @discardableResult
    public func reloadIdentityIfNeeded() -> Bool {
        if identity != nil { return true }
        lastIdentityError = nil

        let (group, groupStatus) = Self.resolveAccessGroup()
        guard let group else {
            identityFailure("keychain unavailable: access group lookup OSStatus \(groupStatus)")
            return false
        }

        let (existing, status) = loadIdentityFromKeychain(group: group)
        switch Self.bootstrapAction(lookupStatus: status, accessGroupResolved: true, found: existing != nil) {
        case .use:
            identity = existing
        case .generate:
            // First launch — generate a new self-signed identity.
            identity = generateAndStoreIdentity(group: group)
        case .fail:
            identityFailure("keychain unavailable: identity lookup OSStatus \(status)")
        }

        if let identity {
            myFingerprint = fingerprintFromIdentity(identity) ?? ""
            logger.log("identity loaded")
        }
        return identity != nil
    }

    // Returns the `SecIdentity` for use with `Network.framework` TLS options.
    public func getIdentity() -> SecIdentity? {
        identity
    }

    // MARK: - Known Hosts

    public func isHostKnown(_ fingerprint: String) -> Bool {
        knownHosts[fingerprint] != nil
    }

    public func addKnownHost(fingerprint: String, name: String) {
        knownHosts[fingerprint] = name
        saveKnownHosts()
    }

    public func removeKnownHost(fingerprint: String) {
        knownHosts.removeValue(forKey: fingerprint)
        saveKnownHosts()
    }

    // MARK: - Fingerprint

    // Compute the SHA-256 fingerprint of a DER-encoded certificate.
    // Output matches the daemon's `generate_fingerprint`: lowercase hex, no separators.
    public static func fingerprint(ofCertificate cert: SecCertificate) -> String {
        let der = SecCertificateCopyData(cert) as Data
        let hash = SHA256.hash(data: der)
        return hash.map { String(format: "%02x", $0) }.joined()
    }

    // MARK: - Private — Keychain

    // Record the failing bootstrap step so the UI can report it. The first failure of a
    // run is the most specific, so later ones do not overwrite it.
    @discardableResult
    private func identityFailure(_ step: String) -> SecIdentity? {
        if lastIdentityError == nil {
            lastIdentityError = step
        }
        logger.error("\(step, privacy: .public)")
        return nil
    }

    // Identity searches do not reliably filter on key attributes, so enumerate the
    // identities in our access group and match on our certificate's common name.
    private func loadIdentityFromKeychain(group: String) -> (SecIdentity?, OSStatus) {
        let identityQuery: [String: Any] = [
            kSecClass as String: kSecClassIdentity,
            kSecUseDataProtectionKeychain as String: true,
            kSecAttrAccessGroup as String: group,
            kSecMatchLimit as String: kSecMatchLimitAll,
            kSecReturnRef as String: true,
        ]
        var identityResult: CFTypeRef?
        let status = SecItemCopyMatching(identityQuery as CFDictionary, &identityResult)
        guard status == errSecSuccess, let identities = identityResult as? [SecIdentity] else {
            return (nil, status)
        }

        let match = identities.first { identity in
            var cert: SecCertificate?
            guard SecIdentityCopyCertificate(identity, &cert) == errSecSuccess, let cert else {
                return false
            }
            return (SecCertificateCopySubjectSummary(cert) as String?) == Self.certCommonName
        }
        return (match, status)
    }

    // The permanent private key from a previous launch, if one was stored.
    private func loadPrivateKeyFromKeychain(group: String) -> (SecKey?, OSStatus) {
        let keyQuery: [String: Any] = [
            kSecClass as String: kSecClassKey,
            kSecUseDataProtectionKeychain as String: true,
            kSecAttrApplicationTag as String: Self.keyTag.data(using: .utf8)!,
            kSecAttrKeyType as String: kSecAttrKeyTypeRSA,
            kSecAttrAccessGroup as String: group,
            kSecReturnRef as String: true,
        ]
        var keyResult: CFTypeRef?
        let status = SecItemCopyMatching(keyQuery as CFDictionary, &keyResult)
        guard status == errSecSuccess else { return (nil, status) }
        return ((keyResult as! SecKey), status)
    }

    private func fingerprintFromIdentity(_ identity: SecIdentity) -> String? {
        var cert: SecCertificate?
        guard SecIdentityCopyCertificate(identity, &cert) == errSecSuccess, let cert else {
            return nil
        }
        return Self.fingerprint(ofCertificate: cert)
    }

    private func loadKnownHosts() {
        knownHosts = Self.storedKnownHosts(in: Self.sharedDefaults)
    }

    // Known hosts as last saved, read without bootstrapping the identity.
    static func storedKnownHosts(in defaults: UserDefaults) -> [String: String] {
        guard let data = defaults.data(forKey: knownHostsKey),
              let hosts = try? JSONDecoder().decode([String: String].self, from: data)
        else { return [:] }
        return hosts
    }

    private func saveKnownHosts() {
        if let data = try? JSONEncoder().encode(knownHosts) {
            Self.sharedDefaults.set(data, forKey: Self.knownHostsKey)
        }
    }

    private func loadLocalDeviceName() {
        if let name = Self.sharedDefaults.string(forKey: Self.localDeviceNameKey) {
            localDeviceName = name
        } else {
            // Default name
            #if canImport(UIKit)
            localDeviceName = UIDevice.current.name
            #else
            localDeviceName = Host.current().localizedName ?? "Mac"
            #endif
        }
    }

    // MARK: - Private — Certificate Generation

    // Generate a 2048-bit RSA keypair + self-signed X.509v3 certificate and
    // store both in the Keychain in the shared access group as a `SecIdentity`.
    private func generateAndStoreIdentity(group: String) -> SecIdentity? {
        // 1. Generate RSA 2048 keypair in Keychain (shared access group)
        let keyAttrs: [String: Any] = [
            kSecAttrKeyType as String: kSecAttrKeyTypeRSA,
            kSecAttrKeySizeInBits as String: 2048,
            kSecUseDataProtectionKeychain as String: true,
            kSecPrivateKeyAttrs as String: [
                kSecAttrIsPermanent as String: true,
                kSecAttrApplicationTag as String: Self.keyTag.data(using: .utf8)!,
                kSecAttrAccessGroup as String: group,
                kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlock,
            ] as [String: Any],
        ]

        // Reuse the key left behind by a partial bootstrap: regenerating it would fail
        // with errSecDuplicateItem and leave the identity permanently unavailable.
        let privateKey: SecKey
        let (existingKey, keyStatus) = loadPrivateKeyFromKeychain(group: group)
        if let existingKey {
            privateKey = existingKey
        } else if keyStatus != errSecItemNotFound {
            // The key may exist but be unreadable right now; never replace it.
            return identityFailure("private key lookup failed: OSStatus \(keyStatus)")
        } else {
            var error: Unmanaged<CFError>?
            guard let newKey = SecKeyCreateRandomKey(keyAttrs as CFDictionary, &error) else {
                let reason = error.map { String(describing: $0.takeRetainedValue()) } ?? "unknown"
                return identityFailure("key generation failed: \(reason)")
            }
            privateKey = newKey
        }

        guard let publicKey = SecKeyCopyPublicKey(privateKey) else {
            return identityFailure("failed to derive public key")
        }

        // 2. Get public key PKCS#1 DER
        guard let pubKeyDER = SecKeyCopyExternalRepresentation(publicKey, nil) as Data? else {
            return identityFailure("failed to export public key")
        }

        // 3. Build self-signed X.509v3 certificate
        guard let certDER = buildSelfSignedCertificate(
            publicKeyDER: pubKeyDER,
            privateKey: privateKey,
            commonName: Self.certCommonName
        ) else {
            return identityFailure("failed to build certificate")
        }

        // 4. Import certificate into Keychain (shared access group).
        // Certificates carry no accessibility attribute; passing one fails with errSecParam.
        guard let certificate = SecCertificateCreateWithData(nil, certDER as CFData) else {
            return identityFailure("failed to create SecCertificate from DER")
        }

        // Drop a stale certificate from an earlier bootstrap so the stored one always
        // pairs with the key above.
        let staleCertQuery: [String: Any] = [
            kSecClass as String: kSecClassCertificate,
            kSecUseDataProtectionKeychain as String: true,
            kSecAttrLabel as String: Self.certLabel,
            kSecAttrAccessGroup as String: group,
        ]
        SecItemDelete(staleCertQuery as CFDictionary)

        let addCertQuery: [String: Any] = [
            kSecClass as String: kSecClassCertificate,
            kSecUseDataProtectionKeychain as String: true,
            kSecValueRef as String: certificate,
            kSecAttrLabel as String: Self.certLabel,
            kSecAttrAccessGroup as String: group,
        ]
        let addStatus = SecItemAdd(addCertQuery as CFDictionary, nil)
        guard addStatus == errSecSuccess || addStatus == errSecDuplicateItem else {
            return identityFailure("failed to add certificate to keychain: OSStatus \(addStatus)")
        }

        // 5. Retrieve the paired identity
        guard let identity = loadIdentityFromKeychain(group: group).0 else {
            return identityFailure("certificate stored but identity lookup failed")
        }
        return identity
    }

    // MARK: - ASN.1 DER Construction

    // Build a minimal self-signed X.509v3 certificate in DER format.
    private func buildSelfSignedCertificate(
        publicKeyDER: Data,
        privateKey: SecKey,
        commonName: String
    ) -> Data? {
        let now = Date()
        let tenYears = now.addingTimeInterval(315_360_000) // 10 years in seconds

        // OIDs
        let oidSHA256RSA: [UInt8] = [0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0B]
        let oidRSA: [UInt8] = [0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01]
        let oidCN: [UInt8] = [0x55, 0x04, 0x03]

        // AlgorithmIdentifier: sha256WithRSAEncryption
        let sigAlgId = asn1Sequence(asn1OID(oidSHA256RSA) + asn1Null())

        // Name: CN=commonName
        let nameAttr = asn1Sequence(asn1OID(oidCN) + asn1UTF8String(commonName))
        let nameRDN = asn1Set(nameAttr)
        let name = asn1Sequence(nameRDN)

        // Validity
        let validity = asn1Sequence(asn1UTCTime(now) + asn1UTCTime(tenYears))

        // SubjectPublicKeyInfo
        let spkiAlg = asn1Sequence(asn1OID(oidRSA) + asn1Null())
        let spki = asn1Sequence(spkiAlg + asn1BitString(Array(publicKeyDER)))

        // Serial number (random 8 bytes)
        var serialBytes = [UInt8](repeating: 0, count: 8)
        _ = SecRandomCopyBytes(kSecRandomDefault, serialBytes.count, &serialBytes)
        serialBytes[0] &= 0x7F // Ensure positive
        // A zero leading byte would make asn1Integer emit a non-minimal DER INTEGER.
        if serialBytes[0] == 0 { serialBytes[0] = 1 }

        // TBSCertificate
        let version = asn1ExplicitTag(0, asn1Integer([0x02])) // v3
        let serial = asn1Integer(serialBytes)

        let tbsContents = version + serial + sigAlgId + name + validity + name + spki
        let tbsDER = asn1Sequence(tbsContents)

        // Sign the TBSCertificate with the private key
        var signError: Unmanaged<CFError>?
        guard let signatureData = SecKeyCreateSignature(
            privateKey,
            .rsaSignatureMessagePKCS1v15SHA256,
            Data(tbsDER) as CFData,
            &signError
        ) as Data? else {
            let reason = signError.map { String(describing: $0.takeRetainedValue()) } ?? "unknown"
            identityFailure("signing failed: \(reason)")
            return nil
        }

        // Final Certificate structure
        let certContents = tbsDER + sigAlgId + asn1BitString(Array(signatureData))
        let certDER = asn1Sequence(certContents)

        return Data(certDER)
    }

    // MARK: - ASN.1 Primitives

    private func asn1Length(_ length: Int) -> [UInt8] {
        if length < 128 {
            return [UInt8(length)]
        } else if length < 256 {
            return [0x81, UInt8(length)]
        } else if length < 65536 {
            return [0x82, UInt8(length >> 8), UInt8(length & 0xFF)]
        } else {
            return [0x83, UInt8(length >> 16), UInt8((length >> 8) & 0xFF), UInt8(length & 0xFF)]
        }
    }

    private func asn1Sequence(_ contents: [UInt8]) -> [UInt8] {
        [0x30] + asn1Length(contents.count) + contents
    }

    private func asn1Set(_ contents: [UInt8]) -> [UInt8] {
        [0x31] + asn1Length(contents.count) + contents
    }

    private func asn1Integer(_ value: [UInt8]) -> [UInt8] {
        var bytes = value
        // Ensure the integer is positive (leading bit must be 0)
        if let first = bytes.first, first & 0x80 != 0 {
            bytes.insert(0x00, at: 0)
        }
        return [0x02] + asn1Length(bytes.count) + bytes
    }

    private func asn1BitString(_ contents: [UInt8]) -> [UInt8] {
        // Prepend the "unused bits" count (always 0 for byte-aligned data)
        let payload = [0x00] + contents
        return [0x03] + asn1Length(payload.count) + payload
    }

    private func asn1Null() -> [UInt8] {
        [0x05, 0x00]
    }

    private func asn1OID(_ oid: [UInt8]) -> [UInt8] {
        [0x06, UInt8(oid.count)] + oid
    }

    private func asn1UTF8String(_ string: String) -> [UInt8] {
        let bytes = Array(string.utf8)
        return [0x0C] + asn1Length(bytes.count) + bytes
    }

    private func asn1UTCTime(_ date: Date) -> [UInt8] {
        let bytes = Array(Self.utcTimeString(date).utf8)
        return [0x17, UInt8(bytes.count)] + bytes
    }

    // YYMMDDHHMMSSZ, always Gregorian/UTC/ASCII digits.
    static func utcTimeString(_ date: Date) -> String {
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = TimeZone(secondsFromGMT: 0)!
        let c = calendar.dateComponents([.year, .month, .day, .hour, .minute, .second], from: date)
        return String(
            format: "%02d%02d%02d%02d%02d%02dZ",
            c.year! % 100, c.month!, c.day!, c.hour!, c.minute!, c.second!
        )
    }

    private func asn1ExplicitTag(_ tag: UInt8, _ contents: [UInt8]) -> [UInt8] {
        let tagByte = 0xA0 | tag
        return [tagByte] + asn1Length(contents.count) + contents
    }
}
