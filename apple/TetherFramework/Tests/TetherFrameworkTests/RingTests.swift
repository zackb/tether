//
//  RingTests.swift
//  TetherFrameworkTests
//

import Foundation
import Testing
@testable import TetherFramework

struct RingTests {
    @Test func decodesClipboardRing() {
        let ring = Ring.decode(Data(#"{"v":1,"seq":7,"k":"clip"}"#.utf8))
        #expect(ring?.kind == .clipboard)
        #expect(ring?.seq == 7)
        #expect(ring?.isFor(fingerprint: "anything") == true)
    }

    @Test func fileRingIsOnlyForItsPhone() {
        let ring = Ring.decode(Data(#"{"v":1,"seq":8,"k":"file","to":"ABCDEF0123456789","x":1}"#.utf8))
        #expect(ring?.kind == .files(to: "ABCDEF0123456789"))
        #expect(ring?.isFor(fingerprint: "abcdef0123456789ffff") == true)
        #expect(ring?.isFor(fingerprint: "0000000000000000ffff") == false)
    }

    @Test func rejectsOtherVersionsKindsAndMalformed() {
        #expect(Ring.decode(Data(#"{"v":2,"seq":1,"k":"clip"}"#.utf8)) == nil)
        #expect(Ring.decode(Data(#"{"v":1,"seq":1,"k":"sms"}"#.utf8)) == nil)
        #expect(Ring.decode(Data(#"{"v":1,"seq":1,"k":"file"}"#.utf8)) == nil)
        #expect(Ring.decode(Data("{\"v\":1,\"seq\":1,\"k\":\"cl".utf8)) == nil) // cut off at the MTU
    }

    @Test func emptyPrefixMatchesNobody() {
        let ring = Ring.decode(Data(#"{"v":1,"seq":1,"k":"file","to":""}"#.utf8))
        #expect(ring?.isFor(fingerprint: "abc") == false)
    }
}

struct ReceivedFilesTests {
    private let dir = URL(fileURLWithPath: "/tmp/received")

    @Test func keepsAFreeName() {
        #expect(ReceivedFiles.uniqueURL(in: dir, for: "photo.jpg") { _ in false }.lastPathComponent == "photo.jpg")
    }

    @Test func numbersATakenName() {
        let taken: Set<String> = ["photo.jpg", "photo(1).jpg", "notes"]
        let exists = { (url: URL) in taken.contains(url.lastPathComponent) }
        #expect(ReceivedFiles.uniqueURL(in: dir, for: "photo.jpg", exists: exists).lastPathComponent == "photo(2).jpg")
        #expect(ReceivedFiles.uniqueURL(in: dir, for: "notes", exists: exists).lastPathComponent == "notes(1)")
    }

    @Test func dropsDirectoriesFromTheSendersName() {
        let url = ReceivedFiles.uniqueURL(in: dir, for: "../../etc/passwd") { _ in false }
        #expect(url == dir.appendingPathComponent("passwd"))
    }

    @Test func backgroundRecordsAreTakenOnce() throws {
        let defaults = try #require(UserDefaults(suiteName: "ReceivedFilesTests-\(UUID().uuidString)"))
        ReceivedFiles.recordBackground(.init(filename: "a.pdf", size: 1), defaults: defaults)
        ReceivedFiles.recordBackground(.init(filename: "b.pdf", size: 2), defaults: defaults)
        #expect(ReceivedFiles.takeBackground(defaults: defaults).map(\.filename) == ["a.pdf", "b.pdf"])
        #expect(ReceivedFiles.takeBackground(defaults: defaults).isEmpty)
    }
}
