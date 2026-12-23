import Foundation

/// Marks a chunk error that means "the source file was changed". The reading
/// side puts it in `HelperFileChunkData.error`; relays may add a prefix. It
/// is the only error text a receiver may look for.
let kSourceChangedToken = "SOURCE_CHANGED"

/// Whether `error` contains the token as a word of its own. Error texts may
/// quote file names.
func isSourceChangedError(_ error: String) -> Bool {
    func isWordPart(_ character: Character) -> Bool {
        character.isLetter || character.isNumber || character == "_"
    }
    var rest = error.startIndex..<error.endIndex
    while let found = error.range(of: kSourceChangedToken, range: rest) {
        let startsWord = found.lowerBound == error.startIndex
            || !isWordPart(error[error.index(before: found.lowerBound)])
        let endsWord = found.upperBound == error.endIndex || !isWordPart(error[found.upperBound])
        if startsWord && endsWord { return true }
        rest = found.upperBound..<error.endIndex
    }
    return false
}

/// Identity of a file's contents, as far as the file system tells.
struct FileStamp: Equatable {
    let size: UInt64
    let modifiedSeconds: Int
    let modifiedNanoseconds: Int
    let device: Int64
    let inode: UInt64

    init(_ info: stat) {
        size = UInt64(max(info.st_size, 0))
        modifiedSeconds = Int(info.st_mtimespec.tv_sec)
        modifiedNanoseconds = Int(info.st_mtimespec.tv_nsec)
        device = Int64(info.st_dev)
        inode = UInt64(info.st_ino)
    }

    /// Stamp of the file at `path`, following symlinks as opening it does.
    init?(path: String) {
        var info = stat()
        guard stat(path, &info) == 0 else { return nil }
        self.init(info)
    }

    init?(fileDescriptor: Int32) {
        var info = stat()
        guard fstat(fileDescriptor, &info) == 0 else { return nil }
        self.init(info)
    }

    /// Whether both are the same file, whatever its contents are now.
    func isSameFile(as other: FileStamp?) -> Bool {
        device == other?.device && inode == other?.inode
    }
}

/// Answers FILE_CHUNK_REQUESTs for the files that were last copied locally
/// (server mode: a remote client pastes them).
///
/// A transfer needs many requests, and the file may be edited in between.
/// Each transfer is therefore remembered with the stamp of the version it
/// reads, and a chunk is refused with `kSourceChangedToken` when the file no
/// longer matches, so that a receiver never assembles a mix of two versions.
///
/// Two pastes of one copy have the same transfer ID. A paste that finds the
/// file edited may only move on to the new version when nobody is still
/// reading the old one; otherwise both are refused. Copying the edited file
/// again gives a new ID, because the peers derive it from path, size and
/// modification time.
///
/// The path is opened for every chunk: a descriptor kept open would go on
/// reading the old file after an editor has replaced it.
final class LocalFileChunkServer {
    static let defaultChunkSize: UInt32 = 256 * 1024
    /// Same cap as the Windows and Linux helpers.
    static let maxChunkSize: UInt32 = 4 * 1024 * 1024

    /// A transfer that asked for nothing this long is taken for abandoned.
    static let defaultIdleTime: TimeInterval = 60
    static let defaultMaxTransfers = 1024

    /// A file as it was when the copy was reported.
    private final class ReportedFile {
        let path: String
        let stamp: FileStamp?
        /// What the receiver was told; it relies on this size.
        var announcedSize: UInt64 { stamp?.size ?? 0 }

        init(path: String, stamp: FileStamp?) {
            self.path = path
            self.stamp = stamp
        }
    }

    private struct TransferKey: Hashable {
        let transferID: String
        let fileID: String
    }

    /// The version of a file that a transfer reads.
    private final class Transfer {
        /// One per transfer and file: chunk 0 may replace the stamp the later
        /// chunks are checked against, so they must not overtake it, while a
        /// slow volume holding up one file must not hold up the others.
        let queue = DispatchQueue(
            label: "com.leviathan.clipboard-helper.localfile", qos: .userInitiated)
        // Guarded by the server's lock.
        var lastUse: UInt64 = 0
        var isOver = false

        // The rest is touched only on `queue`.
        private(set) var path: String
        private(set) var stamp: FileStamp?
        /// From the first served chunk until every byte was served, or the
        /// receiver was told that the source changed. The last chunk alone
        /// proves nothing: pipelined ones may overtake each other.
        private(set) var isRunning = false
        /// Everything but chunk 0 is refused, also when the edit is undone.
        private(set) var isChanged = false
        var lastAskedAt: TimeInterval = 0
        private var served = IndexSet()
        /// Chunk 0 was served twice: maybe two pastes at once, and the bytes
        /// served no longer tell when both are done.
        private var isShared = false

        init(file: ReportedFile) {
            path = file.path
            stamp = file.stamp
        }

        func use(_ newPath: String, stamp newStamp: FileStamp) {
            path = newPath
            stamp = newStamp
            isRunning = false
            isChanged = false
        }

        func refuseLaterChunks() {
            if isRunning { isChanged = true }
        }

        func resume() { isChanged = false }

        /// The receiver was told and has given up. Its requests that are
        /// still on their way must not get the new version, so `isChanged`
        /// stays until the next paste begins.
        func noteReceiverTold() {
            refuseLaterChunks()
            isRunning = false
        }

        func noteServed(offset: UInt64, count: Int) {
            guard count > 0, let size = stamp?.size else { return }
            if !isRunning {
                isRunning = true
                isShared = false
                served = IndexSet()
            }
            if offset == 0 && served.contains(0) { isShared = true }
            served.insert(integersIn: Int(offset)..<Int(offset) + count)
            if !isShared && served.contains(integersIn: 0..<Int(size)) { isRunning = false }
        }
    }

    private struct ChunkError: Error {
        let message: String
        var isSourceChanged: Bool { message.hasPrefix(kSourceChangedToken) }

        static func sourceChanged(_ reason: String) -> ChunkError {
            ChunkError(message: "\(kSourceChangedToken): \(reason)")
        }

        static func posix(_ code: Int32) -> ChunkError {
            ChunkError(message: String(cString: strerror(code)))
        }
    }

    private let send: (Leviathan_HelperFileChunkData) -> Void
    private let idleTime: TimeInterval
    private let maxTransfers: Int
    private let now: () -> TimeInterval

    /// Guards the rest: written on the main thread, read on the socket queue.
    private let lock = NSLock()
    private var files: [String: ReportedFile] = [:]
    private var transfers: [TransferKey: Transfer] = [:]
    private var useCount: UInt64 = 0

    /// - Parameter send: Called on an arbitrary queue with each reply.
    init(
        idleTime: TimeInterval = LocalFileChunkServer.defaultIdleTime,
        maxTransfers: Int = LocalFileChunkServer.defaultMaxTransfers,
        now: @escaping () -> TimeInterval = monotonicNow,
        send: @escaping (Leviathan_HelperFileChunkData) -> Void
    ) {
        self.idleTime = idleTime
        self.maxTransfers = maxTransfers
        self.now = now
        self.send = send
    }

    /// Replaces the files on offer. `stamps` are the ones the announced sizes
    /// were taken from; a file without one could not be read at that time.
    func setFiles(_ urls: [String: URL], stamps: [String: FileStamp]) {
        var fresh: [String: ReportedFile] = [:]
        for (fileID, url) in urls {
            fresh[fileID] = ReportedFile(path: url.path, stamp: stamps[fileID])
        }
        lock.lock()
        files = fresh
        lock.unlock()
    }

    /// Returns at once; the reply is sent when the file has been read.
    func handle(_ request: Leviathan_HelperFileChunkRequest) {
        let askedAt = now()
        lock.lock()
        let offered = files[request.fileID]
        let transfer = offered.map { transferLocked(for: request, offered: $0) }
        lock.unlock()
        guard let offered, let transfer else {
            Log.warning("[FileTransfer] FILE_CHUNK_REQUEST for unknown fileID=\(request.fileID)")
            send(Self.errorReply(to: request, message: "file not found"))
            return
        }
        transfer.queue.async { [send, idleTime, lock] in
            let isIdle = askedAt - transfer.lastAskedAt >= idleTime
            let reply = Self.reply(
                to: request, from: transfer, offered: offered, isIdle: isIdle, askedAt: askedAt)
            lock.lock()
            transfer.isOver = !transfer.isRunning
            lock.unlock()
            send(reply)
        }
    }

    // MARK: - Private

    private func transferLocked(
        for request: Leviathan_HelperFileChunkRequest, offered: ReportedFile
    ) -> Transfer {
        let key = TransferKey(transferID: request.transferID, fileID: request.fileID)
        useCount += 1
        if let known = transfers[key] {
            known.lastUse = useCount
            known.isOver = false
            return known
        }
        if transfers.count >= maxTransfers,
           let victim = transfers.min(by: { lhs, rhs in
               // Forgetting a running transfer may end it, so those go last.
               lhs.value.isOver != rhs.value.isOver
                   ? lhs.value.isOver : lhs.value.lastUse < rhs.value.lastUse
           })?.key {
            transfers[victim] = nil
        }
        let transfer = Transfer(file: offered)
        transfer.lastUse = useCount
        transfers[key] = transfer
        return transfer
    }

    private static func reply(
        to request: Leviathan_HelperFileChunkRequest, from transfer: Transfer,
        offered: ReportedFile, isIdle: Bool, askedAt: TimeInterval
    ) -> Leviathan_HelperFileChunkData {
        do {
            let wanted = request.size > 0 ? min(request.size, maxChunkSize) : defaultChunkSize
            let (data, isLast) = request.offset == 0
                ? try readFirst(of: transfer, offered: offered, isIdle: isIdle, length: Int(wanted))
                : try readLater(
                    of: transfer, offered: offered, offset: request.offset, length: Int(wanted), askedAt: askedAt)
            transfer.lastAskedAt = askedAt
            transfer.noteServed(offset: request.offset, count: data.count)
            var chunk = Leviathan_HelperFileChunkData()
            chunk.transferID = request.transferID
            chunk.fileID = request.fileID
            chunk.offset = request.offset
            chunk.data = data
            chunk.isLast = isLast
            Log.debug("[FileTransfer] Served chunk offset=\(request.offset) size=\(data.count) isLast=\(isLast)")
            return chunk
        } catch {
            let message = (error as? ChunkError)?.message ?? error.localizedDescription
            Log.warning("[FileTransfer] Cannot serve fileID=\(request.fileID) offset=\(request.offset): \(message)")
            return errorReply(to: request, message: message)
        }
    }

    private static func errorReply(
        to request: Leviathan_HelperFileChunkRequest, message: String
    ) -> Leviathan_HelperFileChunkData {
        var chunk = Leviathan_HelperFileChunkData()
        chunk.transferID = request.transferID
        chunk.fileID = request.fileID
        chunk.offset = request.offset
        chunk.error = message
        chunk.isLast = true
        return chunk
    }

    /// Chunk 0: a paste begins, or the chunk is asked for again.
    private static func readFirst(
        of transfer: Transfer, offered: ReportedFile, isIdle: Bool, length: Int
    ) throws -> (data: Data, isLast: Bool) {
        let isBusy = transfer.isRunning && !isIdle
        do {
            let chunk = try read(offered.path, offset: 0, length: length) { stamp in
                if isBusy {
                    guard offered.path == transfer.path && stamp == transfer.stamp else {
                        throw ChunkError.sourceChanged("modified while another paste reads it")
                    }
                } else if stamp.size != offered.announcedSize {
                    // Edited since the copy, which is fine as long as the
                    // size the receiver relies on is still right.
                    throw ChunkError.sourceChanged(
                        "size is \(stamp.size), announced \(offered.announcedSize)")
                }
            }
            if isBusy {
                transfer.resume()
            } else {
                transfer.use(offered.path, stamp: chunk.stamp)
            }
            return (chunk.data, chunk.isLast)
        } catch let error as ChunkError where error.isSourceChanged {
            // This answer goes to the new paste; a running transfer does not
            // know yet.
            if isBusy { transfer.refuseLaterChunks() }
            throw error
        }
    }

    private static func readLater(
        of transfer: Transfer, offered: ReportedFile, offset: UInt64, length: Int, askedAt: TimeInterval
    ) throws -> (data: Data, isLast: Bool) {
        transfer.lastAskedAt = askedAt
        do {
            // The new selection may use the same file IDs.
            guard offered.path == transfer.path else {
                throw ChunkError.sourceChanged("another file was copied")
            }
            let chunk = try read(offered.path, offset: offset, length: length) { stamp in
                guard stamp == transfer.stamp, !transfer.isChanged else {
                    throw ChunkError.sourceChanged("modified during the transfer")
                }
            }
            return (chunk.data, chunk.isLast)
        } catch let error as ChunkError where error.isSourceChanged {
            transfer.noteReceiverTold()
            throw error
        }
    }

    /// Reads one chunk of a single version of the file; `check` decides
    /// whether it is the right one.
    private static func read(
        _ path: String, offset: UInt64, length: Int, check: (FileStamp) throws -> Void
    ) throws -> (data: Data, isLast: Bool, stamp: FileStamp) {
        // O_NONBLOCK: opening a FIFO would otherwise wait for a writer.
        let fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)
        guard fd >= 0 else {
            let code = errno
            if code == ENOENT || code == ENOTDIR {
                throw ChunkError.sourceChanged("the file is gone")
            }
            throw ChunkError.posix(code)
        }
        defer { close(fd) }

        let stamp = try stampOfOpenFile(fd)
        try check(stamp)

        // Past the end: an empty last chunk, so the receiver can finish.
        guard offset < stamp.size else { return (Data(), true, stamp) }

        let wanted = Int(min(UInt64(length), stamp.size - offset))
        guard let buffer = malloc(wanted) else { throw ChunkError.posix(ENOMEM) }
        var filled = 0
        while filled < wanted {
            let count = pread(fd, buffer + filled, wanted - filled, off_t(offset) + off_t(filled))
            if count < 0 {
                let code = errno
                if code == EINTR { continue }
                free(buffer)
                throw ChunkError.posix(code)
            }
            if count == 0 { break }
            filled += count
        }
        // Owns `buffer` from here on.
        let data = Data(bytesNoCopy: buffer, count: filled, deallocator: .free)

        guard filled == wanted, try stampOfOpenFile(fd) == stamp else {
            throw ChunkError.sourceChanged("modified while it was read")
        }
        return (data, offset + UInt64(filled) >= stamp.size, stamp)
    }

    private static func stampOfOpenFile(_ fd: Int32) throws -> FileStamp {
        var info = stat()
        guard fstat(fd, &info) == 0 else { throw ChunkError.posix(errno) }
        guard (info.st_mode & S_IFMT) == S_IFREG else {
            throw ChunkError(message: "not a regular file")
        }
        return FileStamp(info)
    }
}
