import Foundation

/// Default chunk size: 256 KB — balances IPC frame size vs. round-trip overhead.
private let kDefaultChunkSize: UInt32 = 256 * 1024

/// Maximum number of FILE_CHUNK_REQUEST messages with no FILE_CHUNK_DATA
/// reply yet — the pipeline depth that hides the per-chunk Unix-socket
/// round trip.  4 × 256 KB = 1 MB of in-flight data per file, which
/// tracks well with macOS pasteboard transfer rates without stressing
/// the helper's process-wide socket frame buffer when many files are
/// downloaded in parallel.  Strict serial (depth=1) was the previous
/// behaviour and made any non-trivial file feel like it was throttled
/// to RTT-bound throughput; depth=4 reaches steady-state TCP-like
/// throughput on a Unix socket without unbounded buffering.
private let kPipelineDepth: Int = 4

/// When a download gives up on a request, and when on the whole file.
/// Tests shorten these.
struct FileTransferTiming {
    /// Pause before a failed chunk is asked for again; doubles per attempt.
    var firstPause: TimeInterval = 0.1
    var longestPause: TimeInterval = 2
    /// How long to keep trying without receiving a byte, once the transfer
    /// has delivered data: long enough for a dropped session to come back.
    var resumeBudget: TimeInterval = 60
    /// The same while the transfer has never delivered anything.
    var startBudget: TimeInterval = 5
    /// A request without a reply counts as failed after this. Peers report
    /// their own timeout after 30 s, so this only catches lost replies.
    var requestTimeout: TimeInterval = 35
}

/// Monotonic seconds. Stands still while the machine sleeps, so sleeping
/// does not use up a budget.
func monotonicNow() -> TimeInterval {
    TimeInterval(DispatchTime.now().uptimeNanoseconds) / 1_000_000_000
}

// MARK: - StaleReplies

/// Requests of downloads that ended or began again, whose replies are still
/// on their way. Replies name only the file and offset, so one of these would
/// pass for the answer to a later request while carrying an older version of
/// the file.
struct StaleReplies {
    private let maxCount: Int

    /// "transferID/fileID" → offset → when the reply is given up.
    private var deadlines: [String: [UInt64: TimeInterval]] = [:]
    private(set) var count = 0

    init(maxCount: Int = 8192) {
        self.maxCount = maxCount
    }

    mutating func add(_ key: String, _ offsets: [UInt64: TimeInterval], now: TimeInterval) {
        guard !offsets.isEmpty else { return }
        if count + offsets.count > maxCount { prune(now: now) }
        count -= deadlines[key]?.count ?? 0
        deadlines[key, default: [:]].merge(offsets) { max($0, $1) }
        count += deadlines[key]?.count ?? 0
    }

    /// Whether a reply that just arrived is one of these; forgets it.
    mutating func take(_ key: String, offset: UInt64, now: TimeInterval) -> Bool {
        guard let deadline = deadlines[key]?.removeValue(forKey: offset) else { return false }
        count -= 1
        if deadlines[key]?.isEmpty == true { deadlines[key] = nil }
        return deadline > now
    }

    /// Until when `offset` must not be asked for; nil when it may be.
    func deadline(_ key: String, offset: UInt64, now: TimeInterval) -> TimeInterval? {
        guard let deadline = deadlines[key]?[offset], deadline > now else { return nil }
        return deadline
    }

    mutating func removeAll() {
        deadlines.removeAll()
        count = 0
    }

    private mutating func prune(now: TimeInterval) {
        deadlines = deadlines.compactMapValues { offsets in
            let kept = offsets.filter { $0.value > now }
            return kept.isEmpty ? nil : kept
        }
        count = deadlines.values.reduce(0) { $0 + $1.count }
        guard count > maxCount / 2 else { return }
        // Thousands of files cancelled within one timeout: let those go that
        // are given up soonest, down to half so that this stays rare.
        let all = deadlines.flatMap { key, offsets in
            offsets.map { (key: key, offset: $0.key, deadline: $0.value) }
        }
        for record in all.sorted(by: { $0.deadline < $1.deadline }).prefix(count - maxCount / 2) {
            deadlines[record.key]?[record.offset] = nil
            if deadlines[record.key]?.isEmpty == true { deadlines[record.key] = nil }
            count -= 1
        }
    }
}

// MARK: - FileTransferCoordinator

/// Coordinates file downloads from the parent process using chunked IPC transfers.
///
/// Flow (client mode — receiving files from remote server via shen/Electron):
///   1. `registerAnnouncement(_:)` is called when ANNOUNCE_DELAYED arrives with files.
///   2. `PasteboardManager` writes `NSFilePromiseProvider` objects to the pasteboard.
///   3. When the user drops/pastes into Finder, `startFileDownload(...)` is called.
///   4. We send up to `kPipelineDepth` `FILE_CHUNK_REQUEST` messages concurrently
///      to the parent process — pipelined to hide IPC round-trip latency.
///   5. The parent responds with `FILE_CHUNK_DATA` messages (possibly out of
///      order with respect to the original request order); we seek + write
///      each one to its own offset.
///   6. `NSProgress` is updated each chunk — Finder shows the native progress dialog.
///   7. The download finishes when every byte range has been received, NOT
///      when an `isLast=true` chunk arrives — pipelined replies can deliver
///      the terminal chunk before earlier ones complete.
///
/// Interruptions: requests are addressed by offset, so asking again is
/// harmless. A failed or unanswered chunk is asked for again after a pause,
/// which resumes the file when the parent's session comes back. Peers report
/// failures as free text; only `kSourceChangedToken` is told apart, because
/// a changed source must end the download at once.
///
/// Flow (server mode — serving local files to the parent Go process):
///   The clipboard-helper itself owns the local file URLs (from `readPasteboard`).
///   When `FILE_CHUNK_REQUEST` arrives from the Go parent, `LocalFileChunkServer`
///   answers it; this coordinator is not involved for server-mode serving.
final class FileTransferCoordinator {

    // MARK: - Outgoing message hook

    /// Set by AppDelegate to actually send a message to the parent process.
    var sendMessage: ((Leviathan_HelperMessage) -> Void)?

    // MARK: - State

    private struct AnnouncementInfo {
        let contentHash: String
        var files: [String: Leviathan_FileMetadata]  // file_id → metadata
    }

    // transferID → info; populated when ANNOUNCE_DELAYED arrives
    private var announcements: [String: AnnouncementInfo] = [:]

    // "transferID/fileID" → active download task, then the ones waiting for
    // it. The same file can be pasted twice at once, but replies only carry
    // the file and offset, and peers refuse a second request for the same
    // offset, so those downloads run one after the other.
    private var downloads: [String: [FileDownloadTask]] = [:]

    // transferID → what its files have received; present while any of them
    // is being downloaded
    private var activity: [String: TransferActivity] = [:]

    private var staleReplies = StaleReplies()

    // Downloads that hold their file open, least recently written first.
    // A paste may have more files than the process may have descriptors.
    private var openTasks: [FileDownloadTask] = []
    private let maxOpenFiles: Int

    // transferID → unfinished downloads. Apart from the queue's state, for
    // the main thread, which must not wait for file I/O.
    private let activeLock = NSLock()
    private var activeCounts: [String: Int] = [:]

    private let timing: FileTransferTiming

    private let queue = DispatchQueue(
        label: "com.leviathan.clipboard-helper.filetransfer",
        qos: .userInitiated
    )

    init(timing: FileTransferTiming = FileTransferTiming(), maxOpenFiles: Int = 32) {
        self.timing = timing
        self.maxOpenFiles = maxOpenFiles
    }

    // MARK: - Registration

    /// Register an incoming announcement so we know which files belong to which transfer.
    func registerAnnouncement(_ announcement: Leviathan_ClipboardAnnouncement) {
        var fileMap: [String: Leviathan_FileMetadata] = [:]
        for file in announcement.files {
            fileMap[file.fileID] = file
        }
        let tid = announcement.transferID
        queue.async {
            self.announcements[tid] = AnnouncementInfo(
                contentHash: announcement.contentHash,
                files: fileMap
            )
        }
        Log.info("[FileTransfer] Registered transfer \(tid) — \(announcement.files.count) file(s)")
    }

    /// Return file metadata for a given transfer and file.
    func fileMetadata(transferID: String, fileID: String) -> Leviathan_FileMetadata? {
        var result: Leviathan_FileMetadata?
        queue.sync { result = announcements[transferID]?.files[fileID] }
        return result
    }

    // MARK: - Download

    /// Start downloading a file from the parent process.
    ///
    /// - Parameters:
    ///   - transferID: Matches the transfer_id in the `ClipboardAnnouncement`.
    ///   - fileID: The specific file to download.
    ///   - fileSize: Expected file size in bytes (used for progress).
    ///   - destURL: Where macOS wants the file written (from `NSFilePromiseProvider`).
    ///   - parentProgress: A `Progress` object hierarchy; a child is added here so
    ///                     Finder's "Copying" progress dialog tracks this file.
    ///   - completion: Called when done (nil = success, non-nil = error).
    func startFileDownload(
        transferID: String,
        fileID: String,
        fileSize: UInt64,
        to destURL: URL,
        parentProgress: Progress,
        completion: @escaping (Error?) -> Void
    ) {
        let key = "\(transferID)/\(fileID)"

        let task = FileDownloadTask(
            fileID: fileID,
            fileSize: fileSize,
            destURL: destURL,
            parentProgress: parentProgress,
            timing: timing,
            queue: queue,
            completion: completion
        )
        task.sendRequest = { [weak self] offset, size in
            self?.sendChunkRequest(transferID: transferID, fileID: fileID, offset: offset, size: size)
        }
        task.transferActivity = { [weak self] in
            self?.activity[transferID] ?? TransferActivity()
        }
        task.replyDeadline = { [weak self] offset in
            self?.staleReplies.deadline(key, offset: offset, now: monotonicNow())
        }
        task.onRequestsAbandoned = { [weak self] deadlines in
            self?.staleReplies.add(key, deadlines, now: monotonicNow())
        }
        task.onFileUsed = { [weak self, weak task] in
            if let task { self?.noteFileUsed(by: task) }
        }
        // Remove the task when (and ONLY when) it decides it is done.
        // Removing on `chunk.isLast` is wrong under pipelining: the
        // terminal chunk can arrive before earlier ones, and dropping the
        // task there would discard the still-in-flight chunks and leave
        // holes on disk.
        task.onFinish = { [weak self, weak task] in
            guard let self else { return }
            self.openTasks.removeAll { $0 === task }
            self.countActive(transferID, -1)
            self.activity[transferID]?.downloadCount -= 1
            if self.activity[transferID]?.downloadCount == 0 {
                self.activity[transferID] = nil
            }
            guard var tasks = self.downloads[key] else { return }
            let wasRunning = tasks.first === task
            tasks.removeAll { $0 === task }
            self.downloads[key] = tasks.isEmpty ? nil : tasks
            if wasRunning { tasks.first?.start() }
        }

        countActive(transferID, 1)
        queue.async { [weak self] in
            guard let self else { return }
            self.activity[transferID, default: TransferActivity()].downloadCount += 1
            self.downloads[key, default: []].append(task)
            if self.downloads[key]?.count == 1 {
                task.start()
            }
        }
    }

    /// Whether any file of the transfer is still being downloaded.
    func hasActiveDownloads(transferID: String) -> Bool {
        activeLock.lock()
        defer { activeLock.unlock() }
        return activeCounts[transferID] != nil
    }

    private func countActive(_ transferID: String, _ change: Int) {
        activeLock.lock()
        defer { activeLock.unlock() }
        let count = (activeCounts[transferID] ?? 0) + change
        activeCounts[transferID] = count > 0 ? count : nil
    }

    /// Files held open right now, for tests.
    var openFileCount: Int { queue.sync { openTasks.count } }

    private func noteFileUsed(by task: FileDownloadTask) {
        if openTasks.last === task { return }
        openTasks.removeAll { $0 === task }
        openTasks.append(task)
        if openTasks.count > maxOpenFiles { openTasks.removeFirst().closeFile() }
    }

    // MARK: - Incoming chunk data

    /// Handle a `FILE_CHUNK_DATA` message arriving from the parent process.
    ///
    /// Does NOT treat `chunk.isLast` as "download complete": under the
    /// pipelined download model the terminal chunk can arrive before earlier
    /// chunks are processed.
    func handleChunkData(_ chunk: Leviathan_HelperFileChunkData) {
        let key = "\(chunk.transferID)/\(chunk.fileID)"
        queue.async { [weak self] in
            guard let self else { return }
            let task = self.downloads[key]?.first
            if self.staleReplies.take(key, offset: chunk.offset, now: monotonicNow()) {
                Log.debug("[FileTransfer] Dropping reply for offset=\(chunk.offset): asked for by an earlier download")
                self.activity[chunk.transferID]?.noteReply(fileID: chunk.fileID, hasData: false)
                task?.requestsUnblocked()
                return
            }
            guard let task else { return }
            self.activity[chunk.transferID]?
                .noteReply(fileID: chunk.fileID, hasData: !chunk.data.isEmpty)
            task.handleChunkData(chunk)
        }
    }

    // MARK: - Cancel

    /// Cancel all active downloads for a transfer that is no longer on
    /// offer, and forget its announcement.
    func cancelTransfer(_ transferID: String) {
        queue.async { [weak self] in
            guard let self else { return }
            self.cancelDownloads(keyPrefix: "\(transferID)/")
            self.announcements.removeValue(forKey: transferID)
        }
    }

    /// Cancel the active downloads of a transfer that can be pasted again.
    func cancelDownloads(transferID: String) {
        queue.async { [weak self] in
            self?.cancelDownloads(keyPrefix: "\(transferID)/")
        }
    }

    /// Cancel every active download (the parent process is gone).
    func cancelAllDownloads() {
        queue.async { [weak self] in
            guard let self else { return }
            self.cancelDownloads(keyPrefix: "")
            // Nobody is left to send them.
            self.staleReplies.removeAll()
        }
    }

    // MARK: - Private helpers

    private func cancelDownloads(keyPrefix: String) {
        let doomed = downloads.filter { keyPrefix.isEmpty || $0.key.hasPrefix(keyPrefix) }
        // Forget them first, so that finishing one does not start the next.
        for key in doomed.keys { downloads[key] = nil }
        for task in doomed.values.joined() { task.cancel() }
    }

    private func sendChunkRequest(transferID: String, fileID: String, offset: UInt64, size: UInt32) {
        var req = Leviathan_HelperFileChunkRequest()
        req.transferID = transferID
        req.fileID = fileID
        req.offset = offset
        req.size = size

        var msg = Leviathan_HelperMessage()
        msg.type = .fileChunkRequest
        msg.payload = .fileChunkRequest(req)
        msg.timestamp = UInt64(Date().timeIntervalSince1970 * 1000)

        sendMessage?(msg)
        Log.debug("[FileTransfer] → FILE_CHUNK_REQUEST transferID=\(transferID) fileID=\(fileID) offset=\(offset)")
    }
}

// MARK: - TransferActivity

/// What the files of one transfer have received. A download on its own cannot
/// tell a dead session from one that is busy with the transfer's other files.
private struct TransferActivity {
    var downloadCount = 0
    /// Last time any file received bytes; nil when none ever did.
    private(set) var lastDataAt: TimeInterval?
    private var latestFileID = ""
    private var latestReplyAt: TimeInterval = 0
    private var latestReplyOfOthersAt: TimeInterval = 0

    mutating func noteReply(fileID: String, hasData: Bool) {
        let now = monotonicNow()
        if fileID != latestFileID {
            latestReplyOfOthersAt = latestReplyAt
            latestFileID = fileID
        }
        latestReplyAt = now
        if hasData { lastDataAt = now }
    }

    /// Last time a file other than `fileID` got a reply, 0 when none did.
    func lastReply(besides fileID: String) -> TimeInterval {
        fileID == latestFileID ? latestReplyOfOthersAt : latestReplyAt
    }
}

// MARK: - FileDownloadTask

private enum FileDownloadError: Error, LocalizedError {
    case createFailed(String)
    case writeFailed(String)
    case fileReplaced
    case serverError(String)
    case sourceChanged
    case cancelled

    var errorDescription: String? {
        switch self {
        case .createFailed(let m): return "Cannot create file: \(m)"
        case .writeFailed(let m): return "Write failed: \(m)"
        case .fileReplaced: return "The file was replaced during the transfer"
        case .serverError(let m): return "Server error: \(m)"
        case .sourceChanged: return "The source file was changed during the transfer"
        case .cancelled: return "Transfer cancelled"
        }
    }
}

/// Manages a single file download: pipelines chunk requests, writes data,
/// reports progress, and asks again for what did not arrive.
///
/// Every byte of the file is in exactly one place: behind a request in
/// `outstanding`, waiting in `retryOffsets`, not requested yet (from
/// `nextRequestOffset` on), or written. The download is complete when only
/// written ones are left, whatever order and size the replies had.
///
/// Chunk 0 is always asked for first, because the peer lets a new version of
/// the file begin there. Asking for it again therefore starts all over.
///
/// Concurrency model: every method on this class is invoked on the
/// FileTransferCoordinator's serial dispatch queue, timers included.
/// Mutations are therefore safe without explicit locking.  The completion
/// callback is hopped to the main queue so callers don't have to be
/// queue-aware.
private final class FileDownloadTask {
    private let fileID: String
    private let fileSize: UInt64
    private let destURL: URL
    private let timing: FileTransferTiming
    private let queue: DispatchQueue
    private let completion: (Error?) -> Void

    // Set by the coordinator before `start`.
    var sendRequest: ((_ offset: UInt64, _ size: UInt32) -> Void)?
    var transferActivity: (() -> TransferActivity)?
    /// Until when an old reply for the offset may arrive, nil if none can.
    var replyDeadline: ((_ offset: UInt64) -> TimeInterval?)?
    /// Requests this task no longer waits for: offset → when to give up on
    /// the reply.
    var onRequestsAbandoned: (([UInt64: TimeInterval]) -> Void)?
    /// The file was opened or written to; may close another task's file.
    var onFileUsed: (() -> Void)?
    var onFinish: (() -> Void)?

    private let progress: Progress
    private var progressUpdatedAt: TimeInterval = 0
    private var fileHandle: FileHandle?
    /// True once this task made the destination file, so it may delete it.
    private var createdFile = false
    /// The destination as this task made it. The user may put another file
    /// at its path meanwhile, which must be neither written to nor deleted.
    private var destination: FileStamp?
    private var receivedBytes: UInt64 = 0

    /// Offset of the next FILE_CHUNK_REQUEST that was never sent before.
    /// Always on the `kDefaultChunkSize` grid, or `fileSize` at the end.
    private var nextRequestOffset: UInt64 = 0

    /// Requests without a reply yet: offset → when it was sent.
    /// Bounded by `kPipelineDepth` so the helper doesn't enqueue
    /// unbounded work into the parent's IPC frame buffer.
    private var outstanding: [UInt64: TimeInterval] = [:]

    /// Offsets to ask for again: failed chunks and the rest of short ones.
    private var retryOffsets: [UInt64] = []

    /// Since when requests have been failing; nil while all is well. While
    /// set, one request at a time probes whether the parent answers again.
    private var interruptedSince: TimeInterval?
    private var failedAttempts = 0
    private var pauseTimer: DispatchWorkItem?
    private var stallTimer: DispatchWorkItem?
    private var unblockTimer: DispatchWorkItem?

    /// Idempotency guard for `finish` — both `handleChunkData` (success
    /// path) and `cancel` (external interruption) can invoke it, and
    /// without this flag the completion callback would fire twice.
    /// Nothing is sent once it is set.
    private var isFinished = false

    init(
        fileID: String,
        fileSize: UInt64,
        destURL: URL,
        parentProgress: Progress,
        timing: FileTransferTiming,
        queue: DispatchQueue,
        completion: @escaping (Error?) -> Void
    ) {
        self.fileID = fileID
        self.fileSize = fileSize
        self.destURL = destURL
        self.timing = timing
        self.queue = queue
        self.completion = completion

        // Create a child progress so Finder's progress dialog sums all files
        let units = Int64(clamping: max(fileSize, 1))
        progress = Progress(totalUnitCount: units)
        parentProgress.addChild(progress, withPendingUnitCount: units)
        // Cancelling the parent progress (Finder's X button) reaches here.
        progress.cancellationHandler = { [weak self] in
            queue.async { [weak self] in self?.cancel() }
        }
    }

    func start() {
        guard !isFinished else { return }
        Log.info("[FileTransfer] Starting download → \(destURL.lastPathComponent) (\(fileSize) B, pipeline=\(kPipelineDepth))")

        // Touch the destination path.  NSFilePromiseProvider promised
        // this URL to Finder before any chunks were requested, so the
        // file must exist (even at 0 bytes) by the time we report
        // success.  FileHandle(forWritingTo:) in `write` also requires
        // the path to already exist.
        let existed = FileManager.default.fileExists(atPath: destURL.path)
        guard FileManager.default.createFile(atPath: destURL.path, contents: nil) else {
            finish(error: FileDownloadError.createFailed(destURL.path))
            return
        }
        createdFile = !existed
        destination = FileStamp(path: destURL.path)

        // Empty file: no IPC round trip needed; the createFile above
        // is sufficient to satisfy the promise.
        if fileSize == 0 {
            finish(error: nil)
            return
        }

        sendRequests(upTo: kPipelineDepth)
    }

    // MARK: File

    private func write(_ data: Data, at offset: UInt64) throws {
        // Opened by the first chunk: a paste starts all its files at once.
        let handle = try fileHandle ?? openFile()
        fileHandle = handle
        onFileUsed?()
        // seek + write must be on the same queue (they are: the
        // coordinator queue serializes all FileDownloadTask calls).
        // `write(contentsOf:)` is the modern throwing variant — the
        // legacy `write(_:)` swallows disk-full and other I/O errors
        // by crashing the process, which is unacceptable for a
        // helper that needs to report failures back to the parent.
        try handle.seek(toOffset: offset)
        try handle.write(contentsOf: data)
    }

    private func openFile() throws -> FileHandle {
        // Does not truncate, so nothing is lost if it is another file.
        let handle = try FileHandle(forWritingTo: destURL)
        guard let opened = FileStamp(fileDescriptor: handle.fileDescriptor),
              opened.isSameFile(as: destination) else {
            try? handle.close()
            throw FileDownloadError.fileReplaced
        }
        return handle
    }

    /// Gives the descriptor back; the next chunk opens the file again.
    func closeFile() {
        do {
            try fileHandle?.close()
            fileHandle = nil
        } catch {
            fileHandle = nil
            // Network volumes may report a failed write only here.
            finish(error: FileDownloadError.writeFailed(error.localizedDescription))
        }
    }

    // MARK: Requests

    /// End of the grid chunk that `offset` lies in, not beyond the file.
    private func chunkEnd(_ offset: UInt64) -> UInt64 {
        let chunk = UInt64(kDefaultChunkSize)
        let rest = chunk - offset % chunk
        return fileSize - offset > rest ? offset + rest : fileSize
    }

    /// The next offset that may be asked for. One that an old reply can
    /// still arrive for has to wait.
    private func takeNextOffset() -> UInt64? {
        if nextRequestOffset == 0 {
            guard replyDeadline?(0) == nil else { return nil }
            nextRequestOffset = chunkEnd(0)
            return 0
        }
        if let index = retryOffsets.firstIndex(where: { replyDeadline?($0) == nil }) {
            return retryOffsets.remove(at: index)
        }
        while nextRequestOffset < fileSize {
            let offset = nextRequestOffset
            nextRequestOffset = chunkEnd(offset)
            if replyDeadline?(offset) == nil { return offset }
            retryOffsets.append(offset)
        }
        return nil
    }

    /// Forget every other chunk before chunk 0 is asked for again: it may
    /// come from a newer version of the file than they did.
    private func startOver() {
        abandonRequests()
        retryOffsets.removeAll()
        nextRequestOffset = 0
        receivedBytes = 0
    }

    private func abandonRequests() {
        onRequestsAbandoned?(outstanding.mapValues { stallDeadline(sentAt: $0) })
        outstanding.removeAll()
    }

    /// An old reply arrived or was given up, so its offset may be asked for.
    func requestsUnblocked() {
        guard !isFinished, pauseTimer == nil else { return }
        sendRequests(upTo: interruptedSince == nil ? kPipelineDepth : 1)
    }

    /// Top up the in-flight pipeline to `limit` requests. No-op once the
    /// entire file has been requested.
    private func sendRequests(upTo limit: Int) {
        while outstanding.count < limit {
            guard let offset = takeNextOffset() else {
                armUnblockTimer()
                break
            }
            outstanding[offset] = monotonicNow()
            // Up to the end of the grid chunk, also past the end of the file.
            let size = kDefaultChunkSize - UInt32(offset % UInt64(kDefaultChunkSize))
            sendRequest?(offset, size)
        }
        armStallTimer()
    }

    func handleChunkData(_ chunk: Leviathan_HelperFileChunkData) {
        guard !isFinished else { return }

        // A duplicate, or a reply that came after its request was given up:
        // that range is accounted for elsewhere.
        guard let sentAt = outstanding.removeValue(forKey: chunk.offset) else {
            Log.debug("[FileTransfer] Ignoring reply for offset=\(chunk.offset): not outstanding")
            return
        }

        if !chunk.error.isEmpty {
            if isSourceChangedError(chunk.error) {
                finish(error: FileDownloadError.sourceChanged)
            } else {
                requestFailed(chunk.offset, since: sentAt, reason: chunk.error)
            }
            return
        }

        // Only offsets inside the announced size are requested, so an empty
        // chunk never means "done". Accepting it would leave a hole in a
        // file reported as complete.
        if chunk.data.isEmpty {
            if chunk.isLast {
                finish(error: FileDownloadError.serverError(
                    "source ends at offset \(chunk.offset), announced size is \(fileSize)"))
            } else {
                requestFailed(chunk.offset, since: sentAt, reason: "empty reply")
            }
            return
        }

        // Not past the requested range: the bytes behind it belong to
        // another request, or to a file that grew.
        let data = chunk.data.prefix(Int(chunkEnd(chunk.offset) - chunk.offset))
        do {
            try write(data, at: chunk.offset)
        } catch let error as FileDownloadError {
            finish(error: error)
            return
        } catch {
            finish(error: FileDownloadError.writeFailed(error.localizedDescription))
            return
        }

        receivedBytes += UInt64(data.count)
        updateProgress()

        // A short reply: the rest of the range is still missing.
        let end = chunk.offset + UInt64(data.count)
        if end < chunkEnd(chunk.offset) {
            retryOffsets.append(end)
        }

        if nextRequestOffset >= fileSize && outstanding.isEmpty && retryOffsets.isEmpty {
            finish(error: nil)
            return
        }

        if interruptedSince != nil {
            failedAttempts = 0
            // Data that was already on its way does not cut a pause short:
            // the chunk that failed would be asked for again at once.
            guard pauseTimer == nil else { return }
            interruptedSince = nil
            Log.info("[FileTransfer] Resumed: \(destURL.lastPathComponent) at \(receivedBytes)/\(fileSize) B")
        }
        sendRequests(upTo: kPipelineDepth)
    }

    /// Finder and our panel react to every update on the main thread, so
    /// don't send one per chunk.
    private func updateProgress() {
        let now = monotonicNow()
        guard now - progressUpdatedAt >= 0.05 else { return }
        progressUpdatedAt = now
        progress.completedUnitCount = Int64(clamping: receivedBytes)
    }

    // MARK: Interruptions

    /// The chunk at `offset` did not arrive; its request has been failing
    /// `since` then. Ask again after a pause, or give up.
    private func requestFailed(_ offset: UInt64, since: TimeInterval, reason: String) {
        retryOffsets.append(offset)
        if interruptedSince == nil {
            interruptedSince = since
            Log.warning("[FileTransfer] Interrupted: \(destURL.lastPathComponent) at \(receivedBytes)/\(fileSize) B — \(reason); retrying")
        }
        // The rest of the pipeline failing in the same outage is one attempt.
        guard pauseTimer == nil else { return }

        let lastDataAt = transferActivity?().lastDataAt
        let budget = lastDataAt == nil ? timing.startBudget : timing.resumeBudget
        let silentSince = max(interruptedSince ?? since, lastDataAt ?? 0)
        guard monotonicNow() - silentSince < budget else {
            finish(error: FileDownloadError.serverError(reason))
            return
        }

        let pause = min(timing.firstPause * pow(2, Double(min(failedAttempts, 16))), timing.longestPause)
        failedAttempts += 1
        pauseTimer = schedule(after: pause) { task in
            task.pauseTimer = nil
            if task.retryOffsets.contains(0) { task.startOver() }
            task.sendRequests(upTo: min(task.outstanding.count + 1, kPipelineDepth))
        }
    }

    /// In case the old replies we wait for never come.
    private func armUnblockTimer() {
        guard unblockTimer == nil else { return }
        let waiting = nextRequestOffset == 0 ? [0] : retryOffsets
        guard let due = waiting.compactMap({ replyDeadline?($0) }).min() else { return }
        unblockTimer = schedule(after: max(due - monotonicNow(), 0.001)) { task in
            task.unblockTimer = nil
            task.requestsUnblocked()
        }
    }

    /// Watch the oldest request without a reply.
    private func armStallTimer() {
        guard !isFinished, stallTimer == nil, let oldest = outstanding.values.min() else { return }
        let due = stallDeadline(sentAt: oldest)
        stallTimer = schedule(after: max(due - monotonicNow(), 0.001)) { task in
            task.stallTimer = nil
            task.failStalledRequests()
        }
    }

    /// Replies to other files of the transfer mean that ours may still be
    /// queued behind them in the parent.
    private func stallDeadline(sentAt: TimeInterval) -> TimeInterval {
        let othersAt = transferActivity?().lastReply(besides: fileID) ?? 0
        return max(sentAt, othersAt) + timing.requestTimeout
    }

    private func failStalledRequests() {
        let now = monotonicNow()
        let stalled = outstanding.filter { stallDeadline(sentAt: $0.value) <= now }
        for (offset, sentAt) in stalled.sorted(by: { $0.key < $1.key }) {
            guard !isFinished else { return }
            outstanding[offset] = nil
            requestFailed(offset, since: sentAt, reason: "no reply at offset \(offset)")
        }
        armStallTimer()
    }

    private func schedule(
        after delay: TimeInterval, _ action: @escaping (FileDownloadTask) -> Void
    ) -> DispatchWorkItem {
        let item = DispatchWorkItem { [weak self] in
            guard let self, !self.isFinished else { return }
            action(self)
        }
        queue.asyncAfter(deadline: .now() + delay, execute: item)
        return item
    }

    // MARK: End

    func cancel() {
        finish(error: FileDownloadError.cancelled)
    }

    private func finish(error: Error?) {
        // Idempotent: handleChunkData and cancel() can both reach here for
        // the same task.  Without this guard, the completion callback would
        // fire twice (once with success, once with cancelled).
        if isFinished { return }
        isFinished = true

        pauseTimer?.cancel()
        stallTimer?.cancel()
        unblockTimer?.cancel()
        abandonRequests()
        retryOffsets.removeAll()

        var error = error
        do {
            try fileHandle?.close()
        } catch let closeError {
            // Network volumes may report a failed write only here.
            error = error ?? FileDownloadError.writeFailed(closeError.localizedDescription)
        }
        fileHandle = nil

        if let error {
            // A truncated file must not be left looking like a finished one.
            if createdFile, let current = FileStamp(path: destURL.path) {
                if current.isSameFile(as: destination) {
                    try? FileManager.default.removeItem(at: destURL)
                } else {
                    Log.warning("[FileTransfer] Keeping \(destURL.lastPathComponent): it was replaced during the transfer")
                }
            }
            Log.error("[FileTransfer] Download failed: \(destURL.lastPathComponent) — \(error.localizedDescription)")
        } else {
            Log.info("[FileTransfer] Download complete: \(destURL.lastPathComponent)")
            progress.completedUnitCount = progress.totalUnitCount
        }
        // First, so that the transfer no longer counts as active when the
        // completion runs.
        onFinish?()
        DispatchQueue.main.async { [completion, error] in
            completion(error)
        }
    }
}
