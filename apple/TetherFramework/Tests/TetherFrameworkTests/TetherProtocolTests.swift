import XCTest
@testable import TetherFramework

final class TetherProtocolTests: XCTestCase {
    private func decode(_ wire: Data, inReadsOf size: Int) -> (messages: [TetherMessage], rest: Data) {
        var buffer = Data()
        var scanned = 0
        var messages: [TetherMessage] = []
        var at = 0
        while at < wire.count {
            let end = min(at + size, wire.count)
            buffer.append(wire.subdata(in: at..<end))
            messages += TetherProtocol.decode(buffer: &buffer, scanned: &scanned)
            XCTAssertEqual(scanned, buffer.count)
            at = end
        }
        return (messages, buffer)
    }

    func testSplitsMessagesWhateverTheReadSize() throws {
        var wire = Data("OK\n\n".utf8)
        for seq in 1...3 {
            wire.append(try TetherProtocol.encode(.fileChunk(transferId: "test", chunkIndex: seq, data: "YQ==")))
        }
        wire.append(Data("{\"comm".utf8))

        for size in [1, 2, 7, wire.count] {
            let result = decode(wire, inReadsOf: size)
            XCTAssertEqual(result.messages.compactMap(\.chunkIndex), [1, 2, 3], "reads of \(size)")
            XCTAssertEqual(result.rest, Data("{\"comm".utf8), "reads of \(size)")
        }
    }

    func testDecodeWithoutScanState() throws {
        var buffer = try TetherProtocol.encode(.clipboardSet("hello"))
        buffer.append(Data("partial".utf8))
        XCTAssertEqual(TetherProtocol.decode(buffer: &buffer).first?.content, "hello")
        XCTAssertEqual(buffer, Data("partial".utf8))
    }

    func testReassemblesALargeMessage() throws {
        let payload = Data(repeating: 0xA7, count: 1024 * 1024)
        let wire = try TetherProtocol.encode(.fileChunk(transferId: "test", chunkIndex: 9, data: payload.base64EncodedString()))
        let result = decode(wire, inReadsOf: 16384)
        XCTAssertEqual(result.messages.count, 1)
        XCTAssertEqual(Data(base64Encoded: result.messages.first?.data ?? ""), payload)
        XCTAssertTrue(result.rest.isEmpty)
    }
}
