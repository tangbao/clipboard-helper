import AppKit
import XCTest
@testable import ClipboardHelper

/// PasteboardManager on a private pasteboard, so neither the user's clipboard
/// nor a test running in parallel is involved.
final class PasteboardManagerTests: XCTestCase {

    private var board: NSPasteboard!
    private var manager: PasteboardManager!

    override func setUp() {
        super.setUp()
        board = NSPasteboard.withUniqueName()
        manager = PasteboardManager(pasteboard: board)
    }

    override func tearDown() {
        manager = nil
        board.releaseGlobally()
        board = nil
        super.tearDown()
    }

    private func makePNG(width: Int = 8, height: Int = 4) throws -> Data {
        let bitmap = try XCTUnwrap(NSBitmapImageRep(
            bitmapDataPlanes: nil, pixelsWide: width, pixelsHigh: height,
            bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
            colorSpaceName: .deviceRGB, bytesPerRow: width * 4, bitsPerPixel: 32))
        let pixels = try XCTUnwrap(bitmap.bitmapData)
        for i in 0..<(width * height * 4) { pixels[i] = i % 4 == 3 ? 255 : UInt8(i * 5 & 0xFF) }
        return try XCTUnwrap(bitmap.representation(using: .png, properties: [:]))
    }

    private func announceImage(hash: String) {
        var announcement = Leviathan_ClipboardAnnouncement()
        announcement.contentType = .image
        announcement.contentHash = hash
        manager.announceDelayed(announcement)
    }

    private func provided(hash: String, _ data: Data) -> Leviathan_HelperProvideData {
        var reply = Leviathan_HelperProvideData()
        reply.contentHash = hash
        reply.data = data
        return reply
    }

    // MARK: - Delayed images

    func testPNGPasteDoesNotWaitForTheTIFFConversion() throws {
        let png = try makePNG()
        let pasted = DispatchSemaphore(value: 0)
        let converted = expectation(description: "conversion ran")
        manager.convertToTIFF = { _ in
            // Only returns once the .png paste is through.
            XCTAssertEqual(pasted.wait(timeout: .now() + 5), .success)
            converted.fulfill()
            return Data("tiff".utf8)
        }
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.global().async { manager.provideData(self.provided(hash: "h1", png)) }
        }
        announceImage(hash: "h1")

        manager.pasteboard(board, provideDataForType: .png)
        pasted.signal()
        XCTAssertEqual(board.data(forType: .png), png)
        wait(for: [converted], timeout: 5)
    }

    func testTIFFPasteGetsTheConvertedImage() throws {
        let png = try makePNG()
        let manager: PasteboardManager = self.manager
        var conversions = 0
        manager.convertToTIFF = {
            conversions += 1
            return NSImage(data: $0)?.tiffRepresentation
        }
        manager.onDataRequest = { _ in
            DispatchQueue.global().async { manager.provideData(self.provided(hash: "h2", png)) }
        }
        announceImage(hash: "h2")

        manager.pasteboard(board, provideDataForType: .tiff)
        let tiff = try XCTUnwrap(board.data(forType: .tiff))
        XCTAssertEqual(NSBitmapImageRep(data: tiff)?.pixelsWide, 8)
        XCTAssertEqual(conversions, 1)
    }

    func testPNGFromTIFFKeepsThePixels() throws {
        let png = try makePNG(width: 16, height: 9)
        let original = try XCTUnwrap(NSBitmapImageRep(data: png))
        let tiff = try XCTUnwrap(original.tiffRepresentation)
        let result = try XCTUnwrap(pngData(fromTIFF: tiff).flatMap { NSBitmapImageRep(data: $0) })
        XCTAssertEqual(result.pixelsWide, 16)
        XCTAssertEqual(result.pixelsHigh, 9)
        for x in 0..<16 {
            for y in 0..<9 {
                let got = try XCTUnwrap(result.colorAt(x: x, y: y))
                let want = try XCTUnwrap(original.colorAt(x: x, y: y))
                XCTAssertEqual(got.redComponent, want.redComponent, accuracy: 0.02)
                XCTAssertEqual(got.greenComponent, want.greenComponent, accuracy: 0.02)
                XCTAssertEqual(got.blueComponent, want.blueComponent, accuracy: 0.02)
            }
        }
        XCTAssertNil(pngData(fromTIFF: Data("not an image".utf8)))
    }

    // MARK: - Pasting files by URL

    private func announceTwoFiles() {
        manager.announceDelayed(TestHelpers.makeAnnouncement(
            transferID: "tx", contentHash: "files",
            files: [TestHelpers.makeFileMetadata(id: "0", name: "a.bin", size: 1),
                    TestHelpers.makeFileMetadata(id: "1", name: "b.bin", size: 1)]))
    }

    /// What the system does when an application reads file `index`. Not on
    /// the main thread, where the wait would need a running NSApplication.
    private func paste(_ index: Int) -> String? {
        let item = NSPasteboardItem()
        item.setString(String(index), forType: .init("com.leviathan.clipboard.file-index"))
        let done = expectation(description: "file \(index) provided")
        let manager: PasteboardManager = self.manager, board = self.board
        DispatchQueue.global().async {
            manager.pasteboard(board, item: item, provideDataForType: .fileURL)
            done.fulfill()
        }
        wait(for: [done], timeout: 5)
        return item.string(forType: .fileURL)
    }

    private func spinMain(_ seconds: TimeInterval) {
        let done = expectation(description: "time passed")
        DispatchQueue.main.asyncAfter(deadline: .now() + seconds) { done.fulfill() }
        wait(for: [done], timeout: seconds + 5)
    }

    func testCancelledPasteStaysCancelledAndTheNextOneWorks() {
        manager.cancelledPasteRepublishDelay = 1
        let manager: PasteboardManager = self.manager
        var requests = 0
        manager.onDataRequest = { _ in
            requests += 1
            if requests == 1 {
                DispatchQueue.main.async { manager.cancelFileDownload(transferID: "") }
            } else {
                manager.provideData(self.provided(hash: "files", Data("/tmp/a\n/tmp/b".utf8)))
            }
        }
        announceTwoFiles()
        XCTAssertNil(paste(0))
        XCTAssertNil(paste(1), "the same paste")
        XCTAssertEqual(requests, 1)

        let published = board.changeCount
        spinMain(1.5)
        XCTAssertGreaterThan(board.changeCount, published, "used-up items must be replaced")
        XCTAssertNotNil(paste(0))
        XCTAssertNotNil(paste(1))
        XCTAssertEqual(requests, 2)
    }

    func testCancelledPasteDoesNotReplaceWhatTheUserCopiedSince() {
        manager.cancelledPasteRepublishDelay = 0.2
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.main.async { manager.cancelFileDownload(transferID: "") }
        }
        announceTwoFiles()
        XCTAssertNil(paste(0))
        board.clearContents()
        board.setString("mine", forType: .string)
        spinMain(0.5)
        XCTAssertEqual(board.string(forType: .string), "mine")
    }

    func testCancelWithoutAWaitingPasteDoesNotAnswerTheNextOne() {
        // The promise path: cancelled there, then pasted by URL.
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.global().async {
                manager.provideData(self.provided(hash: "files", Data("/tmp/a\n/tmp/b".utf8)))
            }
        }
        announceTwoFiles()
        manager.cancelFileDownload(transferID: "")
        XCTAssertNotNil(paste(0))
    }

    func testDisconnectEndsAPaste() {
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.main.async { manager.setParentConnected(false) }
        }
        announceTwoFiles()
        XCTAssertNil(paste(0))
        XCTAssertNil(paste(1))
    }

    func testRepublishGivesWayToACopyMadeMeanwhile() {
        manager.cancelledPasteRepublishDelay = 0.1
        manager.fileTransferCoordinator = FileTransferCoordinator()
        let manager: PasteboardManager = self.manager, board: NSPasteboard = self.board
        manager.onDataRequest = { _ in
            DispatchQueue.main.async { manager.cancelFileDownload(transferID: "") }
        }
        announceTwoFiles()
        XCTAssertNil(paste(0))
        // Logged after the first look at the pasteboard, before the write.
        var isCopied = false
        Log.writeSink = { line in
            guard !isCopied, String(decoding: line, as: UTF8.self).contains("Registered transfer") else { return }
            isCopied = true
            board.clearContents()
            board.setString("mine", forType: .string)
        }
        defer { Log.writeSink = { FileHandle.standardError.write($0) } }
        spinMain(0.5)
        XCTAssertTrue(isCopied)
        XCTAssertEqual(board.string(forType: .string), "mine")
    }

    func testPastesWithoutAParentArePublishedAgainOnceItIsBack() {
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            manager.provideData(self.provided(hash: "files", Data("/tmp/a\n/tmp/b".utf8)))
        }
        announceTwoFiles()
        let published = board.changeCount
        // More often than a failing transfer is published again.
        for _ in 0..<5 {
            manager.setParentConnected(false)
            XCTAssertNil(paste(0))
            XCTAssertNil(paste(1))
            spinMain(0.05)
        }
        XCTAssertEqual(board.changeCount, published, "nothing to gain while disconnected")

        manager.setParentConnected(true)
        spinMain(0.05)
        let republished = board.changeCount
        XCTAssertGreaterThan(republished, published)
        XCTAssertNotNil(paste(0))
        manager.setParentConnected(true)
        spinMain(0.05)
        XCTAssertEqual(board.changeCount, republished, "once is enough")
    }

    func testReconnectDoesNotReplaceWhatTheUserCopiedSince() {
        announceTwoFiles()
        manager.setParentConnected(false)
        XCTAssertNil(paste(0))
        board.clearContents()
        board.setString("mine", forType: .string)
        manager.setParentConnected(true)
        spinMain(0.05)
        XCTAssertEqual(board.string(forType: .string), "mine")
    }

    func testCancellingOftenKeepsTwoSetsOfPromises() {
        manager.cancelledPasteRepublishDelay = 0.05
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.main.async { manager.cancelFileDownload(transferID: "") }
        }
        announceTwoFiles()
        for _ in 0..<4 {
            let published = board.changeCount
            XCTAssertNil(paste(0))
            spinMain(0.2)
            XCTAssertGreaterThan(board.changeCount, published)
        }
        XCTAssertEqual(manager.activePromiseProviders.map(\.count), [2, 2])
    }

    // MARK: - One announcement after another

    private func announce(_ type: Leviathan_ClipboardContentType, hash: String) {
        var announcement = Leviathan_ClipboardAnnouncement()
        announcement.contentType = type
        announcement.contentHash = hash
        manager.announceDelayed(announcement)
    }

    private func pastedPNG(after earlier: () -> Void) throws {
        let png = try makePNG()
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.global().async { manager.provideData(self.provided(hash: "img", png)) }
        }
        earlier()
        announceImage(hash: "img")
        manager.pasteboard(board, provideDataForType: .png)
        XCTAssertEqual(board.data(forType: .png), png)
    }

    func testImageAnnouncedAfterFilesIsPasted() throws {
        try pastedPNG(after: announceTwoFiles)
    }

    func testImageAnnouncedAfterAnImageIsPasted() throws {
        try pastedPNG(after: { announceImage(hash: "earlier") })
    }

    func testFilesAnnouncedAfterTextArePasted() {
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            manager.provideData(self.provided(hash: "files", Data("/tmp/a\n/tmp/b".utf8)))
        }
        announce(.text, hash: "text")
        announceTwoFiles()
        XCTAssertNotNil(paste(0))
    }

    func testAnotherOwnerEndsTheAnnouncement() {
        announceTwoFiles()
        XCTAssertEqual(manager.activePromiseProviders.count, 1)
        board.clearContents()
        board.setString("mine", forType: .string)
        _ = board.changeCount
        spinMain(0.05)
        XCTAssertTrue(manager.activePromiseProviders.isEmpty, "our files are gone from the pasteboard")
        XCTAssertNil(paste(0))
    }

    func testFailedPasteIsPublishedAgainAndTheNextOneWorks() {
        let manager: PasteboardManager = self.manager
        var requests = 0
        manager.onDataRequest = { _ in
            requests += 1
            // An empty answer is how the parent reports a failed download.
            let payload = requests == 1 ? Data() : Data("/tmp/a\n/tmp/b".utf8)
            manager.provideData(self.provided(hash: "files", payload))
        }
        announceTwoFiles()
        let published = board.changeCount
        XCTAssertNil(paste(0))
        spinMain(0.2)
        XCTAssertGreaterThan(board.changeCount, published)
        XCTAssertNotNil(paste(0))
        XCTAssertEqual(requests, 2)
    }

    func testRepublishKeepsTheFilesKnownToTheCoordinator() {
        manager.cancelledPasteRepublishDelay = 0.05
        let coordinator = FileTransferCoordinator()
        manager.fileTransferCoordinator = coordinator
        let manager: PasteboardManager = self.manager
        manager.onDataRequest = { _ in
            DispatchQueue.main.async { manager.cancelFileDownload(transferID: "") }
        }
        announceTwoFiles()
        let published = board.changeCount
        XCTAssertNil(paste(0))
        spinMain(0.3)
        XCTAssertGreaterThan(board.changeCount, published)
        // The promise route looks the file up there.
        XCTAssertNotNil(coordinator.fileMetadata(transferID: "tx", fileID: "0"))
        XCTAssertNotNil(coordinator.fileMetadata(transferID: "tx", fileID: "1"))
    }

    // MARK: - Files announced again

    func testSameFilesAnnouncedAgainKeepTheDownloadAndOthersEndIt() throws {
        let coordinator = FileTransferCoordinator()
        manager.fileTransferCoordinator = coordinator
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("clipboard-helper-announce-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }

        let announcement = TestHelpers.makeAnnouncement(
            transferID: "tx", contentHash: "tx",
            files: [TestHelpers.makeFileMetadata(id: "0", name: "a.bin", size: 1_000_000)])
        manager.announceDelayed(announcement)

        let ended = expectation(description: "download ended")
        coordinator.startFileDownload(
            transferID: "tx", fileID: "0", fileSize: 1_000_000,
            to: dir.appendingPathComponent("a.bin"), parentProgress: Progress()
        ) { error in
            XCTAssertNotNil(error)
            ended.fulfill()
        }

        manager.announceDelayed(announcement)
        XCTAssertTrue(coordinator.hasActiveDownloads(transferID: "tx"))

        var changed = announcement
        changed.files[0].fileSize = 999_999
        manager.announceDelayed(changed)
        wait(for: [ended], timeout: 2)
        XCTAssertFalse(coordinator.hasActiveDownloads(transferID: "tx"))
    }
}
