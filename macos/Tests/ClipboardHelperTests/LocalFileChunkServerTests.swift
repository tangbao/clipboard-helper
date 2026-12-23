import XCTest
@testable import ClipboardHelper

final class LocalFileChunkServerTests: XCTestCase {

    private var tempDir: URL!
    private var server: LocalFileChunkServer!
    private let replies = ReplyBox()
    /// Read on the test's thread only: `handle` asks for the time.
    private var clock: TimeInterval = 1000

    /// Collects replies; they arrive on the server's own queues.
    private final class ReplyBox {
        private let lock = NSLock()
        private var items: [Leviathan_HelperFileChunkData] = []
        private let arrived = DispatchSemaphore(value: 0)

        func add(_ chunk: Leviathan_HelperFileChunkData) {
            lock.lock()
            items.append(chunk)
            lock.unlock()
            arrived.signal()
        }

        func next() -> Leviathan_HelperFileChunkData? {
            guard arrived.wait(timeout: .now() + 5) == .success else { return nil }
            lock.lock()
            defer { lock.unlock() }
            return items.removeFirst()
        }
    }

    override func setUpWithError() throws {
        tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("clipboard-helper-chunks-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        let box = replies
        server = LocalFileChunkServer(now: { [unowned self] in self.clock }) { box.add($0) }
    }

    override func tearDown() {
        try? FileManager.default.removeItem(at: tempDir)
        super.tearDown()
    }

    // MARK: - Helpers

    private func makeFile(_ contents: Data, name: String = "f.bin") throws -> URL {
        let url = tempDir.appendingPathComponent(name)
        try contents.write(to: url)
        return url
    }

    /// What PasteboardManager does when the user copies the files.
    private func copy(_ urls: [URL]) {
        let read = clipboardDataFromFileURLs(urls)
        server.setFiles(read.fileIDtoURL, stamps: read.stamps)
    }

    private func request(
        _ fileID: String = "0", transfer: String = "tx", offset: UInt64 = 0, size: UInt32 = 0,
        file: StaticString = #filePath, line: UInt = #line
    ) throws -> Leviathan_HelperFileChunkData {
        var req = Leviathan_HelperFileChunkRequest()
        req.transferID = transfer
        req.fileID = fileID
        req.offset = offset
        req.size = size
        server.handle(req)
        let reply = try XCTUnwrap(replies.next(), "no reply", file: file, line: line)
        XCTAssertEqual(reply.transferID, transfer, file: file, line: line)
        XCTAssertEqual(reply.fileID, fileID, file: file, line: line)
        XCTAssertEqual(reply.offset, offset, file: file, line: line)
        return reply
    }

    private func assertSourceChanged(
        _ reply: Leviathan_HelperFileChunkData,
        file: StaticString = #filePath, line: UInt = #line
    ) {
        XCTAssertTrue(reply.error.hasPrefix("SOURCE_CHANGED: "), "got '\(reply.error)'", file: file, line: line)
        XCTAssertTrue(reply.data.isEmpty, file: file, line: line)
        XCTAssertTrue(reply.isLast, file: file, line: line)
    }

    /// Overwrites the start of the file in place: same inode, same size.
    private func editInPlace(_ url: URL, _ bytes: Data) throws {
        let handle = try FileHandle(forWritingTo: url)
        try handle.write(contentsOf: bytes)
        try handle.close()
        // The clock behind mtime can be coarser than two test statements.
        try FileManager.default.setAttributes(
            [.modificationDate: Date().addingTimeInterval(5)], ofItemAtPath: url.path)
    }

    // MARK: - Contents

    func testChunkBoundaries() throws {
        let contents = TestHelpers.payload(byteCount: 1000)
        copy([try makeFile(contents)])

        let first = try request(size: 400)
        XCTAssertEqual(first.data, contents.subdata(in: 0..<400))
        XCTAssertFalse(first.isLast)

        let middle = try request(offset: 400, size: 599)
        XCTAssertEqual(middle.data, contents.subdata(in: 400..<999))
        XCTAssertFalse(middle.isLast)

        let lastByte = try request(offset: 999, size: 1)
        XCTAssertEqual(lastByte.data, contents.subdata(in: 999..<1000))
        XCTAssertTrue(lastByte.isLast)

        let clipped = try request(offset: 900, size: 400)
        XCTAssertEqual(clipped.data, contents.subdata(in: 900..<1000))
        XCTAssertTrue(clipped.isLast)

        let exact = try request(size: 1000)
        XCTAssertEqual(exact.data, contents)
        XCTAssertTrue(exact.isLast)
    }

    func testOffsetAtOrPastTheEndGivesAnEmptyLastChunk() throws {
        copy([try makeFile(TestHelpers.payload(byteCount: 10))])
        for offset: UInt64 in [10, 11, UInt64.max] {
            let reply = try request(offset: offset, size: 5)
            XCTAssertEqual(reply.error, "")
            XCTAssertTrue(reply.data.isEmpty)
            XCTAssertTrue(reply.isLast)
        }
    }

    func testEmptyFile() throws {
        copy([try makeFile(Data())])
        let reply = try request()
        XCTAssertEqual(reply.error, "")
        XCTAssertTrue(reply.data.isEmpty)
        XCTAssertTrue(reply.isLast)
    }

    func testSizeZeroMeansDefaultAndLargeSizesAreCapped() throws {
        let contents = TestHelpers.payload(byteCount: 5 * 1024 * 1024)
        copy([try makeFile(contents)])

        XCTAssertEqual(try request(size: 0).data.count, 256 * 1024)

        let capped = try request(size: UInt32.max)
        XCTAssertEqual(capped.data, contents.prefix(4 * 1024 * 1024))
        XCTAssertFalse(capped.isLast)
    }

    // MARK: - Refusals

    func testUnknownFileID() throws {
        let reply = try request("7")
        XCTAssertEqual(reply.error, "file not found")
        XCTAssertTrue(reply.isLast)
    }

    func testDirectoryIsAnError() throws {
        let dir = tempDir.appendingPathComponent("folder", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: false)
        copy([dir])
        let reply = try request()
        XCTAssertNotEqual(reply.error, "")
        XCTAssertTrue(reply.data.isEmpty)
    }

    // MARK: - Source changed

    func testSameSizeEditDuringTheTransfer() throws {
        let url = try makeFile(TestHelpers.payload(byteCount: 1000))
        copy([url])
        XCTAssertEqual(try request(size: 100).error, "")
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try request(offset: 100, size: 100))
    }

    func testReplacedFileDuringTheTransfer() throws {
        let contents = TestHelpers.payload(byteCount: 1000)
        let url = try makeFile(contents)
        copy([url])
        XCTAssertEqual(try request(size: 100).error, "")

        // Same contents, size and modification time: only the file differs.
        let date = try XCTUnwrap(
            FileManager.default.attributesOfItem(atPath: url.path)[.modificationDate] as? Date)
        let other = try makeFile(contents, name: "other.bin")
        try FileManager.default.setAttributes([.modificationDate: date], ofItemAtPath: other.path)
        try FileManager.default.removeItem(at: url)
        try FileManager.default.moveItem(at: other, to: url)
        assertSourceChanged(try request(offset: 100, size: 100))
    }

    func testTruncatedGrownAndDeletedDuringTheTransfer() throws {
        let contents = TestHelpers.payload(byteCount: 1000)
        for (name, change) in [
            ("truncated", { (url: URL) in
                let handle = try FileHandle(forWritingTo: url)
                try handle.truncate(atOffset: 500)
                try handle.close()
            }),
            ("grown", { (url: URL) in
                let handle = try FileHandle(forWritingTo: url)
                try handle.seekToEnd()
                try handle.write(contentsOf: Data([1]))
                try handle.close()
            }),
            ("deleted", { (url: URL) in try FileManager.default.removeItem(at: url) }),
        ] as [(String, (URL) throws -> Void)] {
            let url = try makeFile(contents, name: name)
            copy([url])
            XCTAssertEqual(try request(transfer: name, size: 100).error, "", name)
            try change(url)
            assertSourceChanged(try request(transfer: name, offset: 100, size: 100))
            // Also where an unchanged file would report its end.
            assertSourceChanged(try request(transfer: name, offset: 1000, size: 100))
        }
    }

    func testEditBetweenCopyAndPasteServesTheNewContents() throws {
        let url = try makeFile(Data("old text".utf8))
        copy([url])
        try editInPlace(url, Data("new text".utf8))
        XCTAssertEqual(try request(size: 4).data, Data("new ".utf8))
        XCTAssertEqual(try request(offset: 4, size: 4).data, Data("text".utf8))
    }

    func testSizeChangeBetweenCopyAndPasteIsRefused() throws {
        // The receiver was told the old size and would cut the file to it.
        let url = try makeFile(Data("old text".utf8))
        copy([url])
        try Data("new, longer text".utf8).write(to: url)
        assertSourceChanged(try request(size: 4))
        // Copying it again puts it right.
        copy([url])
        XCTAssertEqual(try request(size: 100).data, Data("new, longer text".utf8))
    }

    func testSecondPasteAfterAnEdit() throws {
        let url = try makeFile(Data("old text".utf8))
        copy([url])
        XCTAssertEqual(try request(size: 4).data, Data("old ".utf8))
        XCTAssertEqual(try request(offset: 4, size: 4).data, Data("text".utf8))
        try editInPlace(url, Data("new".utf8))
        XCTAssertEqual(try request(size: 4).data, Data("new ".utf8))
        XCTAssertEqual(try request(offset: 4, size: 4).data, Data("text".utf8))
    }

    func testPipelinedPasteAfterAnEditKeepsChunkZeroFirst() throws {
        // Chunk 0 refreshes what the others are compared with. Requests
        // sent right behind it must not be judged by the old state.
        let url = try makeFile(TestHelpers.payload(byteCount: 64 * 1024))
        for round in 0..<20 {
            copy([url])
            try editInPlace(url, Data([UInt8(round)]))
            for offset in stride(from: 0, to: 64 * 1024, by: 16 * 1024) {
                var req = Leviathan_HelperFileChunkRequest()
                req.fileID = "0"
                req.offset = UInt64(offset)
                req.size = 16 * 1024
                server.handle(req)
            }
            for index in 0..<4 {
                let reply = try XCTUnwrap(replies.next())
                XCTAssertEqual(reply.error, "")
                XCTAssertEqual(reply.offset, UInt64(index * 16 * 1024))
            }
        }
    }

    // MARK: - Pastes sharing a transfer ID

    /// Four chunks of 250 bytes.
    private func chunk(_ index: Int, transfer: String = "tx") throws -> Leviathan_HelperFileChunkData {
        try request(transfer: transfer, offset: UInt64(index * 250), size: 250)
    }

    private func makeCopiedFile() throws -> (url: URL, contents: Data) {
        let contents = TestHelpers.payload(byteCount: 1000)
        let url = try makeFile(contents)
        copy([url])
        return (url, contents)
    }

    func testSecondPasteDuringTheFirstDoesNotMixVersions() throws {
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        XCTAssertEqual(try chunk(1).error, "")
        try editInPlace(url, Data("edited".utf8))
        // Only the second paste hears of it, however often it asks.
        assertSourceChanged(try chunk(0))
        assertSourceChanged(try chunk(0))
        XCTAssertEqual(try chunk(0, transfer: "tx2").error, "")
        assertSourceChanged(try chunk(2))
    }

    func testCopyingAnEditedFileAgainDoesNotMixVersions() throws {
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        try editInPlace(url, Data("edited".utf8))
        copy([url])
        // The first paste may still be running.
        assertSourceChanged(try chunk(0))
        // The peers give the new copy an ID of its own.
        for index in 0...3 { XCTAssertEqual(try chunk(index, transfer: "tx2").error, "") }
        assertSourceChanged(try chunk(1))
    }

    func testPasteAfterTheReceiverWasToldNeedsNoNewCopy() throws {
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(1))
        assertSourceChanged(try chunk(2))
        XCTAssertEqual(try chunk(0).data.prefix(6), Data("edited".utf8))
        XCTAssertEqual(try chunk(1).error, "")
    }

    func testPasteAfterACancelledTransferGetsTheNewVersionAtOnce() throws {
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(1))
        // Still on their way when the receiver gave up. A new copy of the
        // edited file must not make them look like a new paste.
        copy([url])
        assertSourceChanged(try chunk(2))
        assertSourceChanged(try chunk(3))
        XCTAssertEqual(try chunk(0).data.prefix(6), Data("edited".utf8))
        for index in 1...3 { XCTAssertEqual(try chunk(index).error, "") }
    }

    func testRefusedTransferStaysRefusedWhenTheEditIsUndone() throws {
        let (url, contents) = try makeCopiedFile()
        let date = try XCTUnwrap(
            FileManager.default.attributesOfItem(atPath: url.path)[.modificationDate] as? Date)
        // The date read back may be rounded: start from one that is not.
        try FileManager.default.setAttributes([.modificationDate: date], ofItemAtPath: url.path)
        copy([url])
        XCTAssertEqual(try chunk(0).error, "")
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(0))
        try editInPlace(url, contents.prefix(6))
        try FileManager.default.setAttributes([.modificationDate: date], ofItemAtPath: url.path)
        assertSourceChanged(try chunk(1))
        XCTAssertEqual(try chunk(0).error, "")
        XCTAssertEqual(try chunk(1).data, contents.subdata(in: 250..<500))
    }

    func testUnchangedFileCanBePastedAtAnyTime() throws {
        let (_, contents) = try makeCopiedFile()
        for index in [0, 1, 0, 2, 1, 3, 2, 3, 0] {
            XCTAssertEqual(try chunk(index).data, contents.subdata(in: index * 250..<(index + 1) * 250))
        }
    }

    func testLastChunkServedBeforeEarlierOnesDoesNotEndTheTransfer() throws {
        let (url, _) = try makeCopiedFile()
        for index in [0, 1, 3] { XCTAssertEqual(try chunk(index).error, "") }
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(0))
        assertSourceChanged(try chunk(2))
    }

    func testChunksInAnyOrderEndTheTransferOnceAllAreServed() throws {
        let (url, _) = try makeCopiedFile()
        for order in [[1, 0, 3, 2], [3, 2, 1, 0], [0, 1, 3, 2]] {
            for index in order { XCTAssertEqual(try chunk(index).error, "", "\(order)") }
            try editInPlace(url, Data("edit \(order[0])".utf8))
            // The next paste gets the new version.
            XCTAssertEqual(try chunk(0).data.prefix(6), Data("edit \(order[0])".utf8))
            for index in 1...3 { XCTAssertEqual(try chunk(index).error, "", "\(order)") }
        }
    }

    func testOverlappingPastesOnlyEndByIdling() throws {
        let (url, _) = try makeCopiedFile()
        // The first paste is at chunk 2 when the second one begins and
        // delivers the rest; the first still needs its chunk 3.
        for index in [0, 1, 0, 1, 2, 3] { XCTAssertEqual(try chunk(index).error, "") }
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(0))
        clock += LocalFileChunkServer.defaultIdleTime
        XCTAssertEqual(try chunk(0).data.prefix(6), Data("edited".utf8))
    }

    func testAbandonedTransferGivesWayAfterTheIdleTime() throws {
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        clock += 50
        XCTAssertEqual(try chunk(1).error, "")
        try editInPlace(url, Data("edited".utf8))
        clock += 59  // counts from the latest chunk
        assertSourceChanged(try chunk(0))
        clock += 1  // being refused does not prolong it
        XCTAssertEqual(try chunk(0).data.prefix(6), Data("edited".utf8))
        XCTAssertEqual(try chunk(1).error, "")
    }

    func testRunningTransferIsNotServedFromAnotherCopiedFile() throws {
        _ = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        // The new file gets the same file ID and has the same size.
        copy([try makeFile(Data(repeating: 7, count: 1000), name: "g.bin")])
        assertSourceChanged(try chunk(1))
        assertSourceChanged(try chunk(2))
        XCTAssertEqual(try chunk(0).data, Data(repeating: 7, count: 250))
        XCTAssertEqual(try chunk(1).data, Data(repeating: 7, count: 250))
    }

    func testFileNoLongerOnOfferIsAnOrdinaryError() throws {
        let (url, contents) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0).error, "")
        copy([])
        XCTAssertEqual(try chunk(1).error, "file not found")
        // Not final: it goes on when the file is back.
        copy([url])
        XCTAssertEqual(try chunk(1).data, contents.subdata(in: 250..<500))
    }

    func testForgottenTransferIsComparedWithTheReportedVersion() throws {
        let box = replies
        server = LocalFileChunkServer(maxTransfers: 2, now: { 0 }) { box.add($0) }
        let (url, _) = try makeCopiedFile()
        XCTAssertEqual(try chunk(0, transfer: "a").error, "")
        XCTAssertEqual(try chunk(0, transfer: "b").error, "")
        XCTAssertEqual(try chunk(0, transfer: "c").error, "")
        XCTAssertEqual(try chunk(1, transfer: "a").error, "")
        try editInPlace(url, Data("edited".utf8))
        assertSourceChanged(try chunk(1, transfer: "b"))
    }

    func testFinishedTransfersAreForgottenFirst() throws {
        let box = replies
        server = LocalFileChunkServer(maxTransfers: 2, now: { 0 }) { box.add($0) }
        let (url, _) = try makeCopiedFile()
        // Only a remembered transfer accepts the version it began with, which
        // is not the reported one.
        try editInPlace(url, Data("edited".utf8))
        XCTAssertEqual(try chunk(0, transfer: "running").error, "")
        XCTAssertEqual(try request(transfer: "finished", size: 1000).error, "")
        XCTAssertEqual(try chunk(0, transfer: "new").error, "")
        XCTAssertEqual(try chunk(1, transfer: "running").error, "")
    }

    func testSourceChangedIsFoundOnlyAsAWord() {
        for error in ["SOURCE_CHANGED", "SOURCE_CHANGED: gone", "peer: SOURCE_CHANGED", "(SOURCE_CHANGED)",
                      "RESOURCE_CHANGED.log: SOURCE_CHANGED: gone"] {
            XCTAssertTrue(isSourceChangedError(error), error)
        }
        for error in ["", "open RESOURCE_CHANGED.log: denied", "SOURCE_CHANGED_AT", "SOURCE_CHANGED2",
                      "_SOURCE_CHANGED", "\u{e9}SOURCE_CHANGED", "source_changed", "SOURCE_CHANGE"] {
            XCTAssertFalse(isSourceChangedError(error), error)
        }
    }

    // MARK: - Announced metadata

    func testSymlinkIsAnnouncedWithTheSizeOfItsTarget() throws {
        let contents = TestHelpers.payload(byteCount: 5000)
        let target = try makeFile(contents, name: "target.bin")
        let link = tempDir.appendingPathComponent("link.bin")
        try FileManager.default.createSymbolicLink(at: link, withDestinationURL: target)
        XCTAssertEqual(clipboardDataFromFileURLs([link]).data.files[0].fileSize, 5000)
        copy([link])
        XCTAssertEqual(try request().data, contents)
    }
}
