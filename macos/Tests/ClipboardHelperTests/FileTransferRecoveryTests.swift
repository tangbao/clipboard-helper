import XCTest
@testable import ClipboardHelper

/// Interrupted, short, late and missing replies in the download pipeline.
final class FileTransferRecoveryTests: XCTestCase {

    private typealias Request = Leviathan_HelperFileChunkRequest

    private let chunk = TestHelpers.chunkSize
    private var tempDir: URL!
    private var coordinator: FileTransferCoordinator!

    /// Plays the parent. `answer` runs for every request, on `queue`.
    private final class Parent {
        let queue = DispatchQueue(label: "test.parent")
        private let lock = NSLock()
        private var log: [(at: Date, request: Request)] = []
        var answer: ((Request) -> Void)?

        func receive(_ message: Leviathan_HelperMessage) {
            guard case .fileChunkRequest(let request) = message.payload else { return }
            lock.lock()
            log.append((Date(), request))
            lock.unlock()
            queue.async { self.answer?(request) }
        }

        var requests: [(at: Date, request: Request)] {
            lock.lock()
            defer { lock.unlock() }
            return log
        }
    }

    /// One running download and how it ended.
    private final class Download {
        let done: XCTestExpectation
        let url: URL
        var error: Error?
        /// Set when the test is over; a completion that comes later must not
        /// touch the expectation any more. Main thread only.
        var isAbandoned = false
        init(done: XCTestExpectation, url: URL) {
            self.done = done
            self.url = url
        }
    }

    private let parent = Parent()
    private var downloads: [Download] = []

    override func setUpWithError() throws {
        tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("clipboard-helper-recovery-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        useTiming(resume: 10, start: 10, timeout: 10)
    }

    override func tearDown() {
        coordinator.cancelAllDownloads()
        // Wait for the cancel before the directory goes.
        _ = coordinator.openFileCount
        for download in downloads { download.isAbandoned = true }
        downloads.removeAll()
        parent.queue.sync { parent.answer = nil }
        try? FileManager.default.removeItem(at: tempDir)
        super.tearDown()
    }

    // MARK: - Helpers

    private func useTiming(
        firstPause: TimeInterval = 0.02, longestPause: TimeInterval = 0.1,
        resume: TimeInterval, start: TimeInterval, timeout: TimeInterval, maxOpenFiles: Int = 32
    ) {
        coordinator = FileTransferCoordinator(timing: FileTransferTiming(
            firstPause: firstPause, longestPause: longestPause,
            resumeBudget: resume, startBudget: start, requestTimeout: timeout), maxOpenFiles: maxOpenFiles)
        let parent = parent
        coordinator.sendMessage = { parent.receive($0) }
    }

    private func start(
        _ name: String = "out.bin", size: Int, fileID: String = "f",
        progress: Progress = Progress()
    ) -> Download {
        let done = expectation(description: "\(name) finished")
        done.assertForOverFulfill = true
        let download = Download(done: done, url: tempDir.appendingPathComponent(name))
        downloads.append(download)
        coordinator.startFileDownload(
            transferID: "tx", fileID: fileID, fileSize: UInt64(size), to: download.url,
            parentProgress: progress
        ) { error in
            guard !download.isAbandoned else { return }
            download.error = error
            done.fulfill()
        }
        return download
    }

    private func reply(_ request: Request, _ data: Data, isLast: Bool = false, error: String = "") {
        coordinator.handleChunkData(TestHelpers.makeChunk(
            transferID: request.transferID, fileID: request.fileID, offset: request.offset,
            data: data, isLast: isLast, error: error))
    }

    private func serve(_ request: Request, from payload: Data, atMost limit: Int = .max) {
        let data = TestHelpers.slice(
            of: payload, offset: request.offset, maxLength: min(Int(request.size), limit))
        reply(request, data, isLast: Int(request.offset) + data.count >= payload.count)
    }

    private func assertComplete(
        _ download: Download, _ payload: Data, timeout: TimeInterval = 10,
        file: StaticString = #filePath, line: UInt = #line
    ) throws {
        wait(for: [download.done], timeout: timeout)
        XCTAssertNil(download.error, file: file, line: line)
        XCTAssertTrue(try Data(contentsOf: download.url) == payload, "wrong contents", file: file, line: line)
    }

    private func assertFailedAndRemoved(
        _ download: Download, timeout: TimeInterval = 10,
        file: StaticString = #filePath, line: UInt = #line
    ) {
        wait(for: [download.done], timeout: timeout)
        XCTAssertNotNil(download.error, file: file, line: line)
        XCTAssertFalse(FileManager.default.fileExists(atPath: download.url.path),
                       "the partial file must be deleted", file: file, line: line)
    }

    /// Nothing may be sent once a download has ended.
    private func assertNoMoreRequests(file: StaticString = #filePath, line: UInt = #line) {
        let count = parent.requests.count
        Thread.sleep(forTimeInterval: 0.4)
        XCTAssertEqual(parent.requests.count, count, "request after the end", file: file, line: line)
    }

    // MARK: - Short, duplicate and out-of-order replies

    func testShortRepliesAreCompletedByAskingForTheRest() throws {
        let payload = TestHelpers.payload(byteCount: 3 * chunk + 77)
        parent.answer = { [unowned self] in self.serve($0, from: payload, atMost: 100_000) }
        try assertComplete(start(size: payload.count), payload)
        for (_, request) in parent.requests {
            XCTAssertLessThanOrEqual(
                Int(request.offset) % chunk + Int(request.size), chunk,
                "a remainder must not reach into the next chunk")
        }
    }

    func testShortReplyInTheMiddleIsNotReportedAsComplete() {
        let payload = TestHelpers.payload(byteCount: 3 * chunk)
        let chunk = chunk
        parent.answer = { [unowned self] request in
            guard request.offset != UInt64(chunk + 10) else { return }  // never answered
            self.serve(request, from: payload, atMost: request.offset == UInt64(chunk) ? 10 : .max)
        }
        let download = start(size: payload.count)
        download.done.isInverted = true
        waitForRequests(4)  // three chunks and the rest of the short one
        wait(for: [download.done], timeout: 0.4)
        XCTAssertEqual(parent.requests.last?.request.offset, UInt64(chunk + 10))
    }

    func testRandomOrderShortAndDuplicateReplies() throws {
        let payload = TestHelpers.payload(byteCount: 20 * chunk + 1)
        var held: [Request] = []
        var generator = SystemRandomNumberGenerator()
        parent.answer = { [unowned self] request in
            held.append(request)
            // Requests come in groups; answer once they stop coming.
            self.parent.queue.asyncAfter(deadline: .now() + 0.005) {
                held.shuffle(using: &generator)
                for request in held {
                    let limit = Int.random(in: 60_000...300_000, using: &generator)
                    self.serve(request, from: payload, atMost: limit)
                    self.serve(request, from: payload, atMost: limit)
                }
                held.removeAll()
            }
        }
        try assertComplete(start(size: payload.count), payload)
    }

    func testDuplicateReplyDoesNotCompleteTheFile() {
        let payload = TestHelpers.payload(byteCount: 2 * chunk)
        parent.answer = { [unowned self] request in
            guard request.offset == 0 else { return }
            self.serve(request, from: payload)
            self.serve(request, from: payload)
        }
        let download = start(size: payload.count)
        download.done.isInverted = true
        wait(for: [download.done], timeout: 0.4)
    }

    func testRepliesForOffsetsNeverRequestedAreIgnored() throws {
        let payload = TestHelpers.payload(byteCount: chunk)
        let junk = Data(repeating: 0xEE, count: 1000)
        parent.answer = { [unowned self] request in
            var stray = request
            stray.offset = 5
            self.reply(stray, junk)
            self.reply(stray, Data(), error: "SOURCE_CHANGED: old transfer")
            self.serve(request, from: payload)
        }
        try assertComplete(start(size: payload.count), payload)
    }

    func testAnswerLongerThanTheFileIsCut() throws {
        let payload = TestHelpers.payload(byteCount: 100)
        parent.answer = { [unowned self] in self.reply($0, payload + Data([1, 2, 3])) }
        try assertComplete(start(size: payload.count), payload)
    }

    // MARK: - Interruptions

    func testResumesWhenTheSessionComesBack() throws {
        let payload = TestHelpers.payload(byteCount: 30 * chunk)
        var downUntil: Date?
        let chunk = chunk
        parent.answer = { [unowned self] request in
            if downUntil == nil, request.offset >= UInt64(10 * chunk) {
                downUntil = Date().addingTimeInterval(0.5)
            }
            if let until = downUntil, Date() < until {
                self.reply(request, Data(), isLast: true, error: "session closed")
            } else {
                self.serve(request, from: payload)
            }
        }
        try assertComplete(start(size: payload.count), payload)
        // 30 successful ones, up to 4 that hit the outage, then single probes
        // at most every 0.1 s after the first few.
        XCTAssertLessThan(parent.requests.count, 30 + 4 + 15)
    }

    func testPausesGrowAndOnlyOneRequestProbes() {
        useTiming(firstPause: 0.05, longestPause: 10, resume: 0.6, start: 0.6, timeout: 10)
        parent.answer = { [unowned self] in self.reply($0, Data(), error: "session closed") }
        let download = start(size: 20 * chunk)
        assertFailedAndRemoved(download)

        // A full window, then single probes after 0.05, 0.1, 0.2, 0.4 s;
        // fewer when the machine is slow.
        let times = parent.requests.map(\.at)
        XCTAssertLessThanOrEqual(times.count, 8)
        XCTAssertGreaterThanOrEqual(times.count, 6)
        for index in 4..<max(times.count, 4) {
            let pause = 0.05 * pow(2, Double(index - 4))
            XCTAssertGreaterThan(times[index].timeIntervalSince(times[index - 1]), pause * 0.9)
        }
        assertNoMoreRequests()
    }

    func testBudgetIsShortUntilDataHasArrived() {
        useTiming(resume: 60, start: 0.2, timeout: 60)
        parent.answer = { [unowned self] in self.reply($0, Data(), error: "no session") }
        let started = Date()
        let download = start(size: 4 * chunk)
        assertFailedAndRemoved(download)
        XCTAssertLessThan(Date().timeIntervalSince(started), 5)
        XCTAssertTrue(download.error?.localizedDescription.contains("no session") ?? false)
        assertNoMoreRequests()
    }

    func testBudgetIsLongOnceDataHasArrived() {
        useTiming(resume: 0.8, start: 0.01, timeout: 60)
        let payload = TestHelpers.payload(byteCount: 4 * chunk)
        parent.answer = { [unowned self] request in
            if request.offset == 0 {
                self.serve(request, from: payload)
            } else {
                self.reply(request, Data(), error: "session closed")
            }
        }
        let started = Date()
        assertFailedAndRemoved(start(size: payload.count))
        XCTAssertGreaterThanOrEqual(Date().timeIntervalSince(started), 0.75)
    }

    func testEveryReceivedByteRestartsTheBudget() throws {
        // Fails 3 of 4 requests for far longer than the budget.
        useTiming(firstPause: 0.05, longestPause: 0.05, resume: 0.5, start: 0.5, timeout: 60)
        let payload = TestHelpers.payload(byteCount: 8 * chunk)
        var count = 0
        parent.answer = { [unowned self] request in
            count += 1
            if count % 4 == 0 {
                self.serve(request, from: payload)
            } else {
                self.reply(request, Data(), error: "busy")
            }
        }
        try assertComplete(start(size: payload.count), payload, timeout: 20)
    }

    func testOtherFilesOfTheTransferKeepAWaitingFileAlive() throws {
        // File b is refused as "busy" for longer than its budgets while a
        // is served slowly.
        useTiming(resume: 0.4, start: 0.4, timeout: 10)
        let payload = TestHelpers.payload(byteCount: 12 * chunk)
        let small = Data("small".utf8)
        let begun = Date()
        parent.answer = { [unowned self] request in
            if request.fileID == "b" {
                if Date().timeIntervalSince(begun) < 1 {
                    self.reply(request, Data(), error: "busy")
                } else {
                    self.serve(request, from: small)
                }
            } else {
                Thread.sleep(forTimeInterval: 0.1)
                self.serve(request, from: payload)
            }
        }
        let a = start("a.bin", size: payload.count, fileID: "a")
        let b = start("b.bin", size: small.count, fileID: "b")
        try assertComplete(a, payload)
        try assertComplete(b, small)
    }

    func testRequestQueuedBehindAnotherFileIsNotGivenUp() throws {
        // The parent serves a first, for longer than the request timeout.
        useTiming(resume: 10, start: 10, timeout: 0.6)
        let payload = TestHelpers.payload(byteCount: 20 * chunk)
        let small = Data("small".utf8)
        var waiting: Request?
        var served = 0
        parent.answer = { [unowned self] request in
            if request.fileID == "b" {
                waiting = request
            } else {
                Thread.sleep(forTimeInterval: 0.05)
                self.serve(request, from: payload)
                served += 1
            }
            if served == 20, let request = waiting { self.serve(request, from: small) }
        }
        let b = start("b.bin", size: small.count, fileID: "b")
        let a = start("a.bin", size: payload.count, fileID: "a")
        try assertComplete(a, payload)
        try assertComplete(b, small)
        XCTAssertEqual(parent.requests.filter { $0.request.fileID == "b" }.count, 1)
    }

    func testLostReplyIsAskedForAgain() throws {
        useTiming(resume: 10, start: 10, timeout: 0.3)
        let payload = TestHelpers.payload(byteCount: 6 * chunk)
        var lost = false
        let chunk = chunk
        parent.answer = { [unowned self] request in
            if request.offset == UInt64(2 * chunk), !lost {
                lost = true
                return
            }
            self.serve(request, from: payload)
        }
        try assertComplete(start(size: payload.count), payload)
    }

    func testParentThatNeverAnswersFailsTheDownload() {
        useTiming(resume: 0.5, start: 0.1, timeout: 0.2)
        let download = start(size: 4 * chunk)
        assertFailedAndRemoved(download)
        assertNoMoreRequests()
    }

    func testLateReplyAfterItsTimeoutIsHarmless() throws {
        useTiming(firstPause: 0.05, resume: 10, start: 10, timeout: 0.2)
        let payload = TestHelpers.payload(byteCount: 3 * chunk)
        var first = true
        parent.answer = { [unowned self] request in
            guard request.offset == 0, first else { return self.serve(request, from: payload) }
            first = false
            // Arrives while the download is pausing or asking again.
            self.parent.queue.asyncAfter(deadline: .now() + 0.23) {
                self.serve(request, from: payload)
            }
        }
        try assertComplete(start(size: payload.count), payload)
    }

    func testBudgetCountsFromWhenTheFailedRequestWasSent() {
        // The refusal alone takes longer than the budget: no second try.
        useTiming(resume: 0.3, start: 0.3, timeout: 10)
        parent.answer = { [unowned self] request in
            self.parent.queue.asyncAfter(deadline: .now() + 0.5) {
                self.reply(request, Data(), error: "timed out upstream")
            }
        }
        assertFailedAndRemoved(start(size: chunk))
        assertNoMoreRequests()
        XCTAssertEqual(parent.requests.count, 1)
    }

    // MARK: - Replies of an earlier version

    /// Every byte tells the version.
    private func version(_ number: UInt8, chunks: Int) -> Data {
        Data(repeating: number, count: chunks * chunk)
    }

    func testLateReplyOfTheFirstPasteDoesNotReachTheSecond() throws {
        let old = version(1, chunks: 3), new = version(2, chunks: 3)
        let chunk = chunk
        var held: [Request] = []
        parent.answer = { [unowned self] request in
            held.append(request)
            guard held.count <= 3 else {
                // Slower than what is left of the first paste.
                return self.parent.queue.asyncAfter(deadline: .now() + 0.4) { self.serve(request, from: new) }
            }
            guard held.count == 3 else { return }
            // 0 and 1 were read before the edit, 2 after it. The refusal is
            // short and overtakes the data of 1.
            self.serve(held[0], from: old)
            self.reply(held[2], Data(), isLast: true, error: "SOURCE_CHANGED: modified")
            self.parent.queue.asyncAfter(deadline: .now() + 0.2) { self.serve(held[1], from: old) }
        }
        let first = start("one.bin", size: 3 * chunk)
        let second = start("two.bin", size: 3 * chunk)
        assertFailedAndRemoved(first)
        try assertComplete(second, new)
    }

    func testRepliesOfACancelledPasteDoNotReachTheNextOne() throws {
        let old = version(1, chunks: 6), new = version(2, chunks: 6)
        var held: [Request] = []
        var isEdited = false
        parent.answer = { [unowned self] request in
            if isEdited { self.serve(request, from: new) } else { held.append(request) }
        }
        let first = start("one.bin", size: old.count)
        waitForRequests(4)
        coordinator.cancelDownloads(transferID: "tx")
        assertFailedAndRemoved(first)

        parent.queue.sync { isEdited = true }
        let second = start("two.bin", size: new.count)
        assertNoMoreRequests()  // all it could begin with is still open
        parent.queue.async { [unowned self] in for request in held { self.serve(request, from: old) } }
        try assertComplete(second, new)
    }

    func testRepliesThatNeverComeDoNotBlockTheNextPaste() throws {
        useTiming(resume: 10, start: 10, timeout: 0.6)
        let payload = version(2, chunks: 6)
        let first = start("one.bin", size: payload.count)
        waitForRequests(4)
        coordinator.cancelDownloads(transferID: "tx")
        assertFailedAndRemoved(first)
        parent.queue.sync { parent.answer = { [unowned self] in self.serve($0, from: payload) } }
        try assertComplete(start("two.bin", size: payload.count), payload)
    }

    func testDisconnectForgetsOpenRequests() throws {
        let payload = version(2, chunks: 6)
        let first = start("one.bin", size: payload.count)
        waitForRequests(4)
        coordinator.cancelAllDownloads()
        assertFailedAndRemoved(first)
        parent.queue.sync { parent.answer = { [unowned self] in self.serve($0, from: payload) } }
        // The request timeout is 10 s.
        try assertComplete(start("two.bin", size: payload.count), payload, timeout: 5)
    }

    func testAskingForChunkZeroAgainDiscardsTheOthers() throws {
        let old = version(1, chunks: 5), new = version(2, chunks: 5)
        let chunk = chunk
        var late: Request?
        var isEdited = false
        parent.answer = { [unowned self] request in
            if isEdited { return self.serve(request, from: new) }
            switch Int(request.offset) / chunk {
            case 0:
                self.reply(request, Data(), error: "busy")
            case 1, 2:
                self.serve(request, from: old)
            default:
                // Read before the edit, delivered after chunk 0 of the new
                // version.
                isEdited = true
                late = request
                self.parent.queue.asyncAfter(deadline: .now() + 0.3) { self.serve(late!, from: old) }
            }
        }
        try assertComplete(start(size: new.count), new)
        let offsets = parent.requests.map { Int($0.request.offset) / chunk }
        XCTAssertEqual(offsets.filter { $0 == 1 }.count, 2)
    }

    // MARK: - Failures that end the download at once

    func testChangedSourceEndsTheDownloadAtOnce() {
        let payload = TestHelpers.payload(byteCount: 20 * chunk)
        let chunk = chunk
        parent.answer = { [unowned self] request in
            if request.offset >= UInt64(6 * chunk) {
                self.reply(request, Data(), isLast: true,
                           error: "peer error: SOURCE_CHANGED: modified during the transfer")
            } else {
                self.serve(request, from: payload)
            }
        }
        let started = Date()
        let download = start(size: payload.count)
        assertFailedAndRemoved(download)
        XCTAssertLessThan(Date().timeIntervalSince(started), 5, "must not use the retry budget")
        XCTAssertTrue(download.error?.localizedDescription.contains("changed") ?? false)
        assertNoMoreRequests()
    }

    func testErrorNamingAFileLikeTheTokenIsRetried() throws {
        let payload = TestHelpers.payload(byteCount: 3 * chunk)
        var isRefused = false
        parent.answer = { [unowned self] request in
            if request.offset > 0, !isRefused {
                isRefused = true
                self.reply(request, Data(), error: "open RESOURCE_CHANGED.log: denied")
            } else {
                self.serve(request, from: payload)
            }
        }
        try assertComplete(start(size: payload.count), payload)
        XCTAssertTrue(isRefused)
    }

    func testSourceEndingEarlyFailsWithoutRetry() {
        // The source shrank to 1.5 chunks.
        let payload = TestHelpers.payload(byteCount: chunk + chunk / 2)
        parent.answer = { [unowned self] in self.serve($0, from: payload) }
        let started = Date()
        assertFailedAndRemoved(start(size: 3 * chunk))
        XCTAssertLessThan(Date().timeIntervalSince(started), 5)
        assertNoMoreRequests()
    }

    // MARK: - Cancel

    func testCancelDuringAPauseStopsEverything() {
        useTiming(firstPause: 0.2, longestPause: 0.2, resume: 60, start: 60, timeout: 60)
        parent.answer = { [unowned self] in self.reply($0, Data(), error: "session closed") }
        for cancel in [
            { [unowned self] in self.coordinator.cancelTransfer("tx") },
            { [unowned self] in self.coordinator.cancelDownloads(transferID: "tx") },
            { [unowned self] in self.coordinator.cancelAllDownloads() },
        ] {
            let before = parent.requests.count
            let download = start(size: 8 * chunk)
            waitForRequests(before + 4)
            cancel()
            assertFailedAndRemoved(download, timeout: 2)
            assertNoMoreRequests()
        }
    }

    func testCancellingTheProgressCancelsTheDownload() {
        let progress = Progress(totalUnitCount: 1)
        let download = start(size: 8 * chunk, progress: progress)
        waitForRequests(4)
        progress.cancel()
        assertFailedAndRemoved(download, timeout: 2)
    }

    func testFileThatExistedBeforeIsNotDeleted() throws {
        let url = tempDir.appendingPathComponent("out.bin")
        try Data("mine".utf8).write(to: url)
        let download = start(size: chunk)
        waitForRequests(1)
        coordinator.cancelTransfer("tx")
        wait(for: [download.done], timeout: 2)
        XCTAssertNotNil(download.error)
        XCTAssertTrue(FileManager.default.fileExists(atPath: url.path))
    }

    // MARK: - Destination replaced by the user

    private let mine = Data("the user's own file".utf8)

    private func replace(_ url: URL) throws {
        try FileManager.default.removeItem(at: url)
        try mine.write(to: url)
    }

    func testFailedDownloadDoesNotDeleteAFilePutInItsPlace() throws {
        let download = start(size: chunk)
        waitForRequests(1)
        try replace(download.url)
        coordinator.cancelDownloads(transferID: "tx")
        wait(for: [download.done], timeout: 2)
        XCTAssertNotNil(download.error)
        XCTAssertEqual(try? Data(contentsOf: download.url), mine)
    }

    func testChunksAreNotWrittenIntoAFilePutInItsPlace() throws {
        let download = start(size: chunk)
        waitForRequests(1)
        try replace(download.url)
        let request = parent.requests[0].request
        serve(request, from: TestHelpers.payload(byteCount: chunk))
        wait(for: [download.done], timeout: 2)
        XCTAssertTrue(download.error?.localizedDescription.contains("replaced") ?? false)
        XCTAssertEqual(try? Data(contentsOf: download.url), mine)
    }

    func testFileReplacedWhileItWasClosedIsNotReopened() throws {
        useTiming(resume: 10, start: 10, timeout: 10, maxOpenFiles: 1)
        let payload = TestHelpers.payload(byteCount: 2 * chunk)
        let chunk = chunk
        var held: [String: Request] = [:]
        parent.answer = { [unowned self] request in
            if request.offset == UInt64(chunk) {
                held[request.fileID] = request
            } else {
                self.serve(request, from: payload)
            }
        }
        let a = start("a.bin", size: payload.count, fileID: "a")
        waitForRequests(2)
        parent.queue.sync {}
        let b = start("b.bin", size: payload.count, fileID: "b")
        waitForRequests(4)
        parent.queue.sync {}
        XCTAssertEqual(coordinator.openFileCount, 1)  // b's
        try replace(a.url)
        parent.queue.sync { for request in held.values { serve(request, from: payload) } }
        try assertComplete(b, payload)
        wait(for: [a.done], timeout: 2)
        XCTAssertNotNil(a.error)
        XCTAssertEqual(try? Data(contentsOf: a.url), mine)
    }

    // MARK: - Several downloads

    func testSameFilePastedTwiceAtOnce() throws {
        let payload = TestHelpers.payload(byteCount: 9 * chunk)
        let lock = NSLock()
        var open = Set<UInt64>()
        parent.answer = { [unowned self] request in
            lock.lock()
            XCTAssertTrue(open.insert(request.offset).inserted, "duplicate request in flight")
            lock.unlock()
            self.parent.queue.asyncAfter(deadline: .now() + 0.01) {
                lock.lock()
                open.remove(request.offset)
                lock.unlock()
                self.serve(request, from: payload)
            }
        }
        let first = start("one.bin", size: payload.count)
        let second = start("two.bin", size: payload.count)
        try assertComplete(first, payload)
        try assertComplete(second, payload)
        XCTAssertFalse(coordinator.hasActiveDownloads(transferID: "tx"))
    }

    func testManyFilesDoNotKeepAllOfThemOpen() throws {
        useTiming(resume: 10, start: 10, timeout: 10, maxOpenFiles: 4)
        let payloads = (0..<20).map { version(UInt8($0 + 1), chunks: 2) }
        var held: [Request] = []
        var isHolding = true
        let chunk = chunk
        parent.answer = { [unowned self] request in
            // Every file gets its first chunk before any gets its last.
            if isHolding, request.offset >= UInt64(chunk) {
                held.append(request)
            } else {
                self.serve(request, from: payloads[Int(request.fileID)!])
            }
        }
        let all = payloads.indices.map { start("\($0).bin", size: payloads[$0].count, fileID: String($0)) }
        waitForRequests(20 * 2)
        parent.queue.sync {}
        XCTAssertEqual(coordinator.openFileCount, 4)
        parent.queue.async { [unowned self] in
            isHolding = false
            for request in held { self.serve(request, from: payloads[Int(request.fileID)!]) }
        }
        for (download, payload) in zip(all, payloads) { try assertComplete(download, payload) }
        XCTAssertEqual(coordinator.openFileCount, 0)
    }

    func testRegisteringAgainKeepsTheDownload() throws {
        let payload = TestHelpers.payload(byteCount: 6 * chunk)
        let announcement = TestHelpers.makeAnnouncement(
            transferID: "tx", contentHash: "tx",
            files: [TestHelpers.makeFileMetadata(id: "f", name: "out.bin", size: UInt64(payload.count))])
        coordinator.registerAnnouncement(announcement)
        parent.answer = { [unowned self] request in
            self.coordinator.registerAnnouncement(announcement)
            self.serve(request, from: payload)
        }
        try assertComplete(start(size: payload.count), payload)
    }

    func testFullStaleRepliesForgetWhatExpiresFirst() {
        var stale = StaleReplies(maxCount: 8)
        // One key holds both the first and the last to expire.
        stale.add("x", [0: 10, 1: 90], now: 0)
        stale.add("y", [0: 40, 1: 50, 2: 60, 3: 70], now: 0)
        stale.add("z", [0: 20, 1: 30], now: 0)
        stale.add("new", [0: 100], now: 0)
        XCTAssertEqual(stale.count, 5)
        XCTAssertNil(stale.deadline("x", offset: 0, now: 0))
        XCTAssertEqual(stale.deadline("x", offset: 1, now: 0), 90)
        XCTAssertNil(stale.deadline("y", offset: 0, now: 0))
        for offset: UInt64 in 1...3 { XCTAssertNotNil(stale.deadline("y", offset: offset, now: 0)) }
        XCTAssertNil(stale.deadline("z", offset: 1, now: 0))
        XCTAssertNotNil(stale.deadline("new", offset: 0, now: 0))
    }

    private func waitForRequests(_ count: Int, file: StaticString = #filePath, line: UInt = #line) {
        let deadline = Date().addingTimeInterval(5)
        while parent.requests.count < count, Date() < deadline {
            Thread.sleep(forTimeInterval: 0.01)
        }
        XCTAssertGreaterThanOrEqual(parent.requests.count, count, file: file, line: line)
    }
}
