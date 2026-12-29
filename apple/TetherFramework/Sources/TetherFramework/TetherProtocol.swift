//
//  TetherProtocol.swift
//  TetherFramework
//
//  Newline-delimited JSON framing over raw byte streams.
//

import Foundation

// Handles encoding and decoding of `TetherMessage` values using the
// newline-delimited JSON wire format spoken by `tetherd`.
public enum TetherProtocol {
    private static let encoder: JSONEncoder = {
        let e = JSONEncoder()
        e.keyEncodingStrategy = .useDefaultKeys
        return e
    }()

    private static let decoder: JSONDecoder = {
        let d = JSONDecoder()
        d.keyDecodingStrategy = .useDefaultKeys
        return d
    }()

    private static let newline = UInt8(ascii: "\n")

    // MARK: - Encoding

    // Encode a message to its wire representation (JSON + trailing newline).
    public static func encode(_ message: TetherMessage) throws -> Data {
        var data = try encoder.encode(message)
        data.append(newline)
        return data
    }

    // MARK: - Decoding

    // Scan a mutable buffer for complete newline-delimited messages.
    //
    // Parsed messages are returned and their bytes are consumed from `buffer`.
    // Any trailing partial line is left in `buffer` for the next call.
    //
    // Lines that fail JSON parsing (e.g. the daemon's bare `OK\n` response)
    // are silently skipped.
    public static func decode(buffer: inout Data) -> [TetherMessage] {
        var scanned = 0
        return decode(buffer: &buffer, scanned: &scanned)
    }

    // `scanned` is how much of `buffer` is already known to hold no newline. Keep it
    // beside the buffer and start both empty: a large message arrives in many reads,
    // and searching it from the start on each one costs more than the network does.
    static func decode(buffer: inout Data, scanned: inout Int) -> [TetherMessage] {
        var messages: [TetherMessage] = []
        var consumed = 0

        while let end = buffer.withUnsafeBytes({ $0[scanned...].firstIndex(of: newline) }) {
            let line = Data(buffer.dropFirst(consumed).prefix(end - consumed))
            consumed = end + 1
            scanned = consumed

            guard !line.isEmpty else { continue }

            do {
                messages.append(try decoder.decode(TetherMessage.self, from: line))
            } catch {
                // Non-JSON lines (like "OK") are silently ignored.
            }
        }

        if consumed > 0 {
            buffer = Data(buffer.dropFirst(consumed))
        }
        scanned = buffer.count
        return messages
    }
}
