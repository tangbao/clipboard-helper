import AppKit
import Foundation

let KiB = 1024
let MiB = 1024 * 1024

/// One measured run; returns its milliseconds. Checking the result does not
/// count.
typealias Operation = () throws -> Double

enum Target {
    /// The real helper binary.
    case helper
    /// The helper's download code in DownloadHost.
    case downloadHost
}

struct Scenario {
    let name: String
    let target: Target
    /// Moved per operation, 0 = no throughput column.
    var bytes = 0
    let rounds: Int
    var usesPasteboard = false
    /// Checks behavior older builds don't have.
    var skipsBaseline = false
    let prepare: (HelperClient) throws -> Operation
}

/// Files with known contents. DownloadHost writes below `downloads`.
final class TestFiles {
    let root: URL
    let downloads: URL
    private var cache: [String: (paths: [String], contents: [Data])] = [:]

    init() throws {
        root = FileManager.default.temporaryDirectory
            .appendingPathComponent("helper-bench-\(getpid())", isDirectory: true)
        downloads = root.appendingPathComponent("downloads", isDirectory: true)
        try FileManager.default.createDirectory(at: downloads, withIntermediateDirectories: true)
    }

    func remove() {
        try? FileManager.default.removeItem(at: root)
    }

    /// Differs between files and between chunks of any size.
    static func contents(file: Int, size: Int) -> Data {
        var data = Data(count: size)
        data.withUnsafeMutableBytes { (raw: UnsafeMutableRawBufferPointer) in
            var state = UInt64(file + 1) &* 0x9E37_79B9_7F4A_7C15
            for index in 0..<raw.count {
                if index % 8 == 0 { state = state &* 6364136223846793005 &+ 1442695040888963407 }
                raw[index] = UInt8(truncatingIfNeeded: state >> UInt64(8 * (index % 8)))
            }
        }
        return data
    }

    func files(count: Int, size: Int) throws -> (paths: [String], contents: [Data]) {
        let key = "\(count)x\(size)"
        if let files = cache[key] { return files }
        var paths: [String] = []
        var contents: [Data] = []
        for index in 0..<count {
            let url = root.appendingPathComponent("\(key)-\(index).bin")
            let data = TestFiles.contents(file: index, size: size)
            try data.write(to: url)
            paths.append(url.path)
            contents.append(data)
        }
        cache[key] = (paths, contents)
        return (paths, contents)
    }
}

// MARK: - Messages

private func chunkRequest(file: String, offset: Int, size: Int) -> Leviathan_HelperMessage {
    var request = Leviathan_HelperFileChunkRequest()
    request.transferID = "bench"
    request.fileID = file
    request.offset = UInt64(offset)
    request.size = UInt32(size)
    var message = Leviathan_HelperMessage()
    message.type = .fileChunkRequest
    message.payload = .fileChunkRequest(request)
    return message
}

private func getClipboard(_ client: HelperClient) throws -> Leviathan_ClipboardData {
    var message = Leviathan_HelperMessage()
    message.type = .getClipboard
    try client.send(message)
    return try HelperClient.decode(client.expect(.clipboardContent)).clipboard()
}

private func setClipboard(_ client: HelperClient, _ data: Leviathan_ClipboardData) throws {
    var message = Leviathan_HelperMessage()
    message.type = .setClipboard
    message.payload = .clipboardData(data)
    try client.send(message)
}

/// Makes the helper serve `paths`: it puts them on the pasteboard and reads
/// them back like a copy made in Finder.
private func copyFiles(_ client: HelperClient, _ paths: [String]) throws {
    var data = Leviathan_ClipboardData()
    data.contentType = .files
    data.contentHash = "bench-files"
    data.files = paths.map { path in
        var file = Leviathan_FileMetadata()
        file.relativePath = path
        return file
    }
    try setClipboard(client, data)
    let count = try getClipboard(client).files.count
    guard count == paths.count else {
        throw BenchError("the helper lists \(count) files instead of \(paths.count)")
    }
}

extension Leviathan_HelperMessage {
    fileprivate func chunkData() throws -> Leviathan_HelperFileChunkData {
        guard case .fileChunkData(let value)? = payload else { throw BenchError("not a file chunk") }
        return value
    }

    fileprivate func clipboard() throws -> Leviathan_ClipboardData {
        guard case .clipboardData(let value)? = payload else { throw BenchError("no clipboard contents") }
        return value
    }

    fileprivate func progress() throws -> Leviathan_HelperFileTransferProgress {
        guard case .fileTransferProgress(let value)? = payload else { throw BenchError("no progress") }
        return value
    }
}

// MARK: - Local → remote

/// The parent reads local files chunk by chunk with `depth` requests open.
private func serveFiles(
    _ name: String, _ files: TestFiles, count: Int, size: Int, chunk: Int, depth: Int, rounds: Int
) -> Scenario {
    Scenario(name: name, target: .helper, bytes: count * size, rounds: rounds, usesPasteboard: true) { client in
        let (paths, contents) = try files.files(count: count, size: size)
        try copyFiles(client, paths)
        let plan = (0..<count).flatMap { file in
            stride(from: 0, to: size, by: chunk).map { (file: file, offset: $0) }
        }
        let requests = try plan.map {
            try HelperClient.encode(chunkRequest(file: String($0.file), offset: $0.offset, size: chunk))
        }
        return {
            var replies: [Data] = []
            replies.reserveCapacity(plan.count)
            var sent = 0
            let start = nowMs()
            while replies.count < plan.count {
                while sent < plan.count && sent - replies.count < depth {
                    try client.send(encoded: requests[sent])
                    sent += 1
                }
                replies.append(try client.expect(.fileChunkData))
            }
            let elapsed = nowMs() - start

            // Replies may come in any order, but each range exactly once.
            var missing = Set(plan.map { $0.file * size + $0.offset })
            for reply in replies {
                let got = try HelperClient.decode(reply).chunkData()
                let offset = Int(got.offset)
                guard got.error.isEmpty else { throw BenchError("chunk error: \(got.error)") }
                guard let file = Int(got.fileID), missing.remove(file * size + offset) != nil else {
                    throw BenchError("unexpected chunk \(got.fileID)@\(offset)")
                }
                let end = min(offset + chunk, size)
                guard got.data == contents[file][offset..<end], got.isLast == (end == size) else {
                    throw BenchError("wrong contents in chunk \(got.fileID)@\(offset)")
                }
            }
            return elapsed
        }
    }
}

/// Reading a copied file list off the pasteboard, as after every copy.
private func listFiles(_ name: String, _ files: TestFiles, count: Int, rounds: Int) -> Scenario {
    Scenario(name: name, target: .helper, rounds: rounds, usesPasteboard: true) { client in
        try copyFiles(client, files.files(count: count, size: 4 * KiB).paths)
        return {
            let start = nowMs()
            let list = try getClipboard(client)
            let elapsed = nowMs() - start
            guard list.files.count == count, list.files.allSatisfy({ $0.fileSize == UInt64(4 * KiB) }) else {
                throw BenchError("wrong file list")
            }
            return elapsed
        }
    }
}

// MARK: - Framing

/// Requests for a file nobody copied: small frames both ways, no disk.
private func smallFrames(_ name: String, count: Int, rounds: Int) -> Scenario {
    Scenario(name: name, target: .helper, rounds: rounds) { client in
        var batch = Data()
        for index in 0..<count {
            batch.append(try HelperClient.encode(chunkRequest(file: "none", offset: index, size: 1)))
        }
        return {
            let start = nowMs()
            try client.send(encoded: batch)
            var replies: [Data] = []
            for _ in 0..<count { replies.append(try client.expect(.fileChunkData)) }
            let elapsed = nowMs() - start
            for (index, reply) in replies.enumerated() {
                let got = try HelperClient.decode(reply).chunkData()
                guard got.offset == UInt64(index), got.error == "file not found" else {
                    throw BenchError("wrong reply \(index)")
                }
            }
            return elapsed
        }
    }
}

/// Data for an announcement that is gone: received, decoded and dropped.
private func largeFrames(_ name: String, count: Int, size: Int, rounds: Int) -> Scenario {
    Scenario(name: name, target: .helper, bytes: count * size, rounds: rounds) { client in
        var provide = Leviathan_HelperProvideData()
        provide.contentHash = "no-such-announcement"
        provide.data = TestFiles.contents(file: 0, size: size)
        var message = Leviathan_HelperMessage()
        message.type = .provideData
        message.payload = .provideData(provide)
        let frame = try HelperClient.encode(message)
        // Handled in order, so its answer means that the frames are through.
        let fence = try HelperClient.encode(chunkRequest(file: "none", offset: 7, size: 1))
        return {
            let start = nowMs()
            for _ in 0..<count { try client.send(encoded: frame) }
            try client.send(encoded: fence)
            let reply = try client.expect(.fileChunkData)
            let elapsed = nowMs() - start
            guard try HelperClient.decode(reply).chunkData().offset == 7 else {
                throw BenchError("wrong reply")
            }
            return elapsed
        }
    }
}

// MARK: - Remote → local

/// Fails every request for a while once half of the transfer is through.
private final class Outage {
    private let seconds: Double
    private let threshold: Int
    private var served = 0
    private var began: Double?

    init(seconds: Double, after threshold: Int) {
        self.seconds = seconds
        self.threshold = threshold
    }

    /// Only called on the client's reader thread.
    func swallowsRequest() -> Bool {
        if served >= threshold && began == nil { began = nowMs() }
        if let began, nowMs() - began < seconds * 1000 { return true }
        served += 1
        return false
    }

    var happened: Bool { began != nil }
}

/// The helper downloads files from the parent. `latencyMs` delays each reply
/// on its own, like a network round trip; replies do not wait for each other.
private func downloadFiles(
    _ name: String, _ files: TestFiles, count: Int, size: Int, latencyMs: Int = 0,
    outageSeconds: Double = 0, rounds: Int
) -> Scenario {
    Scenario(
        name: name, target: .downloadHost, bytes: outageSeconds > 0 ? 0 : count * size,
        rounds: rounds, skipsBaseline: outageSeconds > 0
    ) { client in
        let chunk = 256 * KiB
        let contents = (0..<count).map { TestFiles.contents(file: $0, size: size) }
        var serial = 0
        let network = DispatchQueue(label: "bench.network", attributes: .concurrent)

        return {
            serial += 1
            let transferID = "bench-\(getpid())-\(serial)"
            // Prepared up front so that the parent's side costs little.
            var replies: [String: Data] = [:]
            for file in 0..<count {
                for offset in stride(from: 0, to: size, by: chunk) {
                    let end = min(offset + chunk, size)
                    var reply = Leviathan_HelperFileChunkData()
                    reply.transferID = transferID
                    reply.fileID = String(file)
                    reply.offset = UInt64(offset)
                    reply.data = contents[file].subdata(in: offset..<end)
                    reply.isLast = end == size
                    var message = Leviathan_HelperMessage()
                    message.type = .fileChunkData
                    message.payload = .fileChunkData(reply)
                    replies["\(file)@\(offset)"] = try HelperClient.encode(message)
                }
            }
            let outage = outageSeconds > 0
                ? Outage(seconds: outageSeconds, after: replies.count / 2) : nil
            let prepared = replies
            client.setHandler { [unowned client] frame in
                guard HelperClient.type(of: frame) == Leviathan_HelperMessageType.fileChunkRequest.rawValue,
                      case .fileChunkRequest(let request)? = try? HelperClient.decode(frame).payload
                else { return false }
                if outage?.swallowsRequest() == true {
                    var failure = Leviathan_HelperFileChunkData()
                    failure.transferID = request.transferID
                    failure.fileID = request.fileID
                    failure.offset = request.offset
                    failure.error = "session closed"
                    failure.isLast = true
                    var message = Leviathan_HelperMessage()
                    message.type = .fileChunkData
                    message.payload = .fileChunkData(failure)
                    try? client.send(message)
                    return true
                }
                // An unknown range stays unanswered and fails by timeout.
                guard let reply = prepared["\(request.fileID)@\(request.offset)"] else { return true }
                if latencyMs == 0 {
                    try? client.send(encoded: reply)
                } else {
                    network.asyncAfter(deadline: .now() + .milliseconds(latencyMs)) { [weak client] in
                        try? client?.send(encoded: reply)
                    }
                }
                return true
            }
            defer { client.setHandler(nil) }

            var announcement = Leviathan_ClipboardAnnouncement()
            announcement.contentType = .files
            announcement.contentHash = transferID
            announcement.transferID = transferID
            announcement.files = (0..<count).map { index in
                var file = Leviathan_FileMetadata()
                file.fileID = String(index)
                file.filename = "\(transferID)-\(index).bin"
                file.fileSize = UInt64(size)
                return file
            }
            var message = Leviathan_HelperMessage()
            message.type = .announceDelayed
            message.payload = .announcement(announcement)

            let start = nowMs()
            try client.send(message)
            let done = try HelperClient.decode(client.expect(.fileTransferProgress)).progress()
            let elapsed = nowMs() - start

            guard done.success else { throw BenchError("download failed: \(done.errorMessage)") }
            if let outage, !outage.happened { throw BenchError("the outage never happened") }
            for (index, file) in announcement.files.enumerated() {
                let url = files.downloads.appendingPathComponent(file.filename)
                guard try Data(contentsOf: url) == contents[index] else {
                    throw BenchError("\(file.filename) has the wrong contents")
                }
                try FileManager.default.removeItem(at: url)
            }
            return elapsed
        }
    }
}

// MARK: - Images

/// SET_CLIPBOARD with an image, then GET_CLIPBOARD: decode, publish, read
/// back, encode as PNG, hash.
private func imageRoundTrip(_ name: String, width: Int, height: Int, rounds: Int) -> Scenario {
    Scenario(name: name, target: .helper, rounds: rounds, usesPasteboard: true) { client in
        let image = try TestImage(width: width, height: height)
        var data = Leviathan_ClipboardData()
        data.contentType = .image
        data.contentHash = "bench-image"
        data.payload = image.png
        return {
            let start = nowMs()
            try setClipboard(client, data)
            let got = try getClipboard(client)
            let elapsed = nowMs() - start
            guard got.contentType == .image else { throw BenchError("the clipboard holds no image") }
            try image.check(got.payload)
            return elapsed
        }
    }
}

/// Another application (this one) pastes a remote image.
private func imagePaste(
    _ name: String, type: NSPasteboard.PasteboardType, width: Int, height: Int, rounds: Int
) -> Scenario {
    Scenario(name: name, target: .helper, rounds: rounds, usesPasteboard: true) { client in
        let image = try TestImage(width: width, height: height)
        client.setHandler { [unowned client] frame in
            guard HelperClient.type(of: frame) == Leviathan_HelperMessageType.dataRequest.rawValue,
                  case .dataRequest(let request)? = try? HelperClient.decode(frame).payload
            else { return false }
            var provide = Leviathan_HelperProvideData()
            provide.contentHash = request.contentHash
            provide.data = image.png
            var message = Leviathan_HelperMessage()
            message.type = .provideData
            message.payload = .provideData(provide)
            try? client.send(message)
            return true
        }
        var serial = 0
        return {
            serial += 1
            var announcement = Leviathan_ClipboardAnnouncement()
            announcement.contentType = .image
            announcement.contentHash = "bench-paste-\(serial)"
            var message = Leviathan_HelperMessage()
            message.type = .announceDelayed
            message.payload = .announcement(announcement)
            let pasteboard = NSPasteboard.general
            let before = pasteboard.changeCount
            try client.send(message)
            let deadline = Date().addingTimeInterval(5)
            while pasteboard.changeCount == before || pasteboard.types?.contains(type) != true {
                guard Date() < deadline else { throw BenchError("the image was not announced") }
                usleep(1000)
            }

            let start = nowMs()
            let pasted = pasteboard.data(forType: type)
            let elapsed = nowMs() - start
            guard let pasted else { throw BenchError("the paste returned nothing") }
            try image.check(pasted)
            return elapsed
        }
    }
}

// MARK: - All

func allScenarios(_ files: TestFiles) -> [Scenario] {
    [
        serveFiles("file-serve/64MiB/64KiB", files, count: 1, size: 64 * MiB, chunk: 64 * KiB, depth: 4, rounds: 8),
        serveFiles("file-serve/64MiB/256KiB", files, count: 1, size: 64 * MiB, chunk: 256 * KiB, depth: 4, rounds: 10),
        serveFiles("file-serve/64MiB/1MiB", files, count: 1, size: 64 * MiB, chunk: 1 * MiB, depth: 4, rounds: 10),
        serveFiles("file-serve/1000x4KiB", files, count: 1000, size: 4 * KiB, chunk: 256 * KiB, depth: 4, rounds: 8),
        listFiles("file-list/1000", files, count: 1000, rounds: 8),
        downloadFiles("file-download/64MiB", files, count: 1, size: 64 * MiB, rounds: 10),
        downloadFiles("file-download/200x4KiB", files, count: 200, size: 4 * KiB, rounds: 10),
        downloadFiles("file-download/16MiB/10ms", files, count: 1, size: 16 * MiB, latencyMs: 10, rounds: 6),
        downloadFiles("file-download/16MiB/outage-1s", files, count: 1, size: 16 * MiB, outageSeconds: 1, rounds: 2),
        smallFrames("frames/5000-small", count: 5000, rounds: 10),
        largeFrames("frames/64x1MiB-in", count: 64, size: 1 * MiB, rounds: 10),
        imageRoundTrip("image-round-trip/1080p", width: 1920, height: 1080, rounds: 6),
        imagePaste("image-paste/1080p-png", type: .png, width: 1920, height: 1080, rounds: 6),
        imagePaste("image-paste/1080p-tiff", type: .tiff, width: 1920, height: 1080, rounds: 6),
    ]
}
