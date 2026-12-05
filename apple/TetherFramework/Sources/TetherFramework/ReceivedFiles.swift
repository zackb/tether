//
//  ReceivedFiles.swift
//  TetherFramework
//
//  Where files sent from the desktop are saved, for the app in the foreground
//  and for a background wake alike, and a list of what arrived in the
//  background for the Files tab to show once the app is opened.
//

import Foundation

public enum ReceivedFiles {
    // A file saved while the app was in the background.
    public struct Record: Codable, Sendable, Equatable {
        public let filename: String
        public let size: Int64
        public let date: Date

        public init(filename: String, size: Int64, date: Date = Date()) {
            self.filename = filename
            self.size = size
            self.date = date
        }

        // Kept by name: the app's container path changes between installs.
        public var url: URL? {
            try? ReceivedFiles.directory().appendingPathComponent(filename)
        }
    }

    private static let pendingKey = "TetherBackgroundReceived"

    // Documents/Received on iOS, shown in the Files app. Downloads on macOS, like tetherd's $XDG_DOWNLOAD_DIR.
    public static func directory() throws -> URL {
        let fm = FileManager.default
        #if os(macOS)
        return try fm.url(for: .downloadsDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
        #else
        let docs = try fm.url(for: .documentDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
        let dir = docs.appendingPathComponent("Received", isDirectory: true)
        try fm.createDirectory(at: dir, withIntermediateDirectories: true, attributes: nil)
        return dir
        #endif
    }

    // `filename` in `dir`, or `name(1).ext`, `name(2).ext`… if taken. Only the last path component is used.
    public static func uniqueURL(in dir: URL, for filename: String, exists: (URL) -> Bool = {
        FileManager.default.fileExists(atPath: $0.path)
    }) -> URL {
        let name = URL(fileURLWithPath: filename).lastPathComponent
        let base = URL(fileURLWithPath: name).deletingPathExtension().lastPathComponent
        let ext = URL(fileURLWithPath: name).pathExtension
        var candidate = dir.appendingPathComponent(name)
        var counter = 1
        while exists(candidate) {
            let deduped = ext.isEmpty ? "\(base)(\(counter))" : "\(base)(\(counter)).\(ext)"
            candidate = dir.appendingPathComponent(deduped)
            counter += 1
        }
        return candidate
    }

    // Writes `data` under a free name and returns where it went.
    public static func save(_ data: Data, as filename: String) throws -> URL {
        let destination = uniqueURL(in: try directory(), for: filename)
        try data.write(to: destination, options: .atomic)
        return destination
    }

    // MARK: - Background arrivals

    public static func recordBackground(_ record: Record, defaults: UserDefaults = .standard) {
        var records = pending(defaults: defaults)
        records.append(record)
        if let data = try? JSONEncoder().encode(records) {
            defaults.set(data, forKey: pendingKey)
        }
    }

    // Removes and returns what arrived in the background, oldest first.
    public static func takeBackground(defaults: UserDefaults = .standard) -> [Record] {
        let records = pending(defaults: defaults)
        defaults.removeObject(forKey: pendingKey)
        return records
    }

    private static func pending(defaults: UserDefaults) -> [Record] {
        guard let data = defaults.data(forKey: pendingKey) else { return [] }
        return (try? JSONDecoder().decode([Record].self, from: data)) ?? []
    }
}
