//
//  CertificateManagerTests.swift
//  TetherFrameworkTests
//

import Foundation
import Security
import Testing
@testable import TetherFramework

struct CertificateManagerTests {
    // The DER UTCTime field must be 13 ASCII bytes in the Gregorian calendar regardless
    // of the device locale; a locale-aware formatter breaks certificate generation.
    @Test func utcTimeIsGregorianASCII() {
        let encoded = CertificateManager.utcTimeString(Date(timeIntervalSince1970: 1_788_000_000))
        #expect(encoded == "260829104000Z")
        #expect(encoded.utf8.count == 13)
    }

    // A locked keychain must never look like a first launch: minting a new identity
    // would change our fingerprint and break every pairing.
    @Test func lockedKeychainNeverGenerates() {
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecInteractionNotAllowed, accessGroupResolved: true, found: false) == .fail)
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecMissingEntitlement, accessGroupResolved: true, found: false) == .fail)
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecItemNotFound, accessGroupResolved: false, found: false) == .fail)
    }

    @Test func onlyMissingIdentityGenerates() {
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecItemNotFound, accessGroupResolved: true, found: false) == .generate)
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecSuccess, accessGroupResolved: true, found: false) == .generate)
        #expect(CertificateManager.bootstrapAction(lookupStatus: errSecSuccess, accessGroupResolved: true, found: true) == .use)
    }
}
