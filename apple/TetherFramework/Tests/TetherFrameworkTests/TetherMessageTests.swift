//
//  TetherMessageTests.swift
//  TetherFrameworkTests
//

import Foundation
import Testing
@testable import TetherFramework

struct TetherMessageTests {
    private func json(_ message: TetherMessage) throws -> [String: Any] {
        let data = try JSONEncoder().encode(message)
        return try #require(JSONSerialization.jsonObject(with: data) as? [String: Any])
    }

    // A sender only finishes a transfer on file_status with the tetherd field names.
    @Test func fileStatusMatchesTetherd() throws {
        let ok = try json(.fileStatus(transferId: "t1", success: true))
        #expect(ok["command"] as? String == "file_status")
        #expect(ok["transfer_id"] as? String == "t1")
        #expect(ok["status"] as? String == "success")

        let failed = try json(.fileStatus(transferId: "t1", success: false))
        #expect(failed["status"] as? String == "error")
    }

    @Test func clipboardContentCarriesText() throws {
        let reply = try json(.clipboardContent("hello"))
        #expect(reply["command"] as? String == "clipboard_content")
        #expect(reply["content"] as? String == "hello")
    }
}
