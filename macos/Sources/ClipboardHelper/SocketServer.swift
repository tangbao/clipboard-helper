import Foundation
import SwiftProtobuf

/// Manages a Unix domain socket connection for IPC with the parent process.
/// Uses length-prefixed (4-byte little-endian) protobuf framing.
final class SocketServer {
    private let socketPath: String
    private var listenSocket: Int32 = -1
    /// Guards `clientSocket` and `readSource`. The descriptor is closed on
    /// `writeQueue` after `clientSocket` was cleared, so a send that found
    /// itself current cannot end up writing to a reused descriptor.
    private let clientLock = NSLock()
    private var clientSocket: Int32 = -1
    private var readSource: DispatchSourceRead?
    private let queue = DispatchQueue(label: "com.leviathan.clipboard-helper.socket", qos: .userInitiated)
    private let writeQueue = DispatchQueue(label: "com.leviathan.clipboard-helper.socket.write", qos: .userInitiated)
    private var frameReader = FrameReader()  // queue only
    /// Big enough for a whole 256 KiB chunk frame. The macOS default is 8 KiB,
    /// which costs a wakeup of both processes per 8 KiB sent.
    private static let sendBufferSize: Int32 = 512 * 1024

    var onMessage: ((Leviathan_HelperMessage) -> Void)?
    var onClientConnected: (() -> Void)?
    var onClientDisconnected: (() -> Void)?

    init(socketPath: String) {
        self.socketPath = socketPath
    }

    deinit {
        stop()
    }

    // MARK: - Lifecycle

    func start() throws {
        // Remove stale socket file
        unlink(socketPath)

        listenSocket = socket(AF_UNIX, SOCK_STREAM, 0)
        guard listenSocket >= 0 else {
            throw SocketError.createFailed(errno: errno)
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = socketPath.utf8CString
        guard pathBytes.count <= MemoryLayout.size(ofValue: addr.sun_path) else {
            throw SocketError.pathTooLong
        }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: pathBytes.count) { dest in
                for (i, byte) in pathBytes.enumerated() {
                    dest[i] = byte
                }
            }
        }

        let bindResult = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sockPtr in
                bind(listenSocket, sockPtr, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindResult == 0 else {
            throw SocketError.bindFailed(errno: errno)
        }

        // Restrict socket permissions to owner only
        chmod(socketPath, 0o600)

        guard listen(listenSocket, 1) == 0 else {
            throw SocketError.listenFailed(errno: errno)
        }

        Log.info("Socket listening on \(socketPath)")
        acceptConnection()
    }

    func stop() {
        clientLock.lock()
        let source = readSource
        readSource = nil
        disconnectLocked()
        clientLock.unlock()
        source?.cancel()  // its cancel handler closes the descriptor

        if listenSocket >= 0 {
            close(listenSocket)
            listenSocket = -1
        }

        unlink(socketPath)
    }

    // MARK: - Send

    func send(_ message: Leviathan_HelperMessage) {
        clientLock.lock()
        let fd = clientSocket
        clientLock.unlock()
        guard fd >= 0 else { return }

        writeQueue.async { [weak self] in
            guard let self = self, self.isCurrentClient(fd) else { return }
            do {
                let data = try message.serializedData()
                let code = Self.writeFrame(data, to: fd)
                guard code != 0 else { return }
                Log.error("Write failed: \(code)")
                // Part of a frame may be out: nothing sent after it could be
                // understood. The read side then sees EOF and cleans up.
                shutdown(fd, SHUT_RDWR)
            } catch {
                Log.error("Failed to serialize message: \(error)")
            }
        }
    }

    // MARK: - Private

    private func acceptConnection() {
        queue.async { [weak self] in
            guard let self = self, self.listenSocket >= 0 else { return }

            let fd = accept(self.listenSocket, nil, nil)
            guard fd >= 0 else {
                if errno != EINVAL && errno != EBADF {
                    Log.error("Accept failed: \(errno)")
                }
                return
            }

            Log.info("Client connected")
            // A parent that goes away mid-send must not kill us by SIGPIPE.
            var on: Int32 = 1
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
            var size = Self.sendBufferSize
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, socklen_t(MemoryLayout<Int32>.size))

            self.frameReader = FrameReader()
            self.startReading(fd)

            DispatchQueue.main.async {
                self.onClientConnected?()
            }
        }
    }

    private func startReading(_ fd: Int32) {
        let source = DispatchSource.makeReadSource(fileDescriptor: fd, queue: queue)

        source.setEventHandler { [weak self] in
            self?.handleReadEvent(fd)
        }

        source.setCancelHandler { [weak self, writeQueue] in
            self?.forgetClient(fd)
            // After every send that may still be using the descriptor.
            writeQueue.async { close(fd) }

            guard let self = self else { return }
            Log.info("Client disconnected")
            DispatchQueue.main.async {
                self.onClientDisconnected?()
            }
            // Accept next connection
            self.acceptConnection()
        }

        clientLock.lock()
        clientSocket = fd
        readSource = source
        clientLock.unlock()
        source.resume()
    }

    private func isCurrentClient(_ fd: Int32) -> Bool {
        clientLock.lock()
        defer { clientLock.unlock() }
        return clientSocket == fd
    }

    private func forgetClient(_ fd: Int32) {
        clientLock.lock()
        defer { clientLock.unlock() }
        guard clientSocket == fd else { return }
        disconnectLocked()
        readSource = nil
    }

    /// Ends the connection at once, also for a send that is blocked on it.
    private func disconnectLocked() {
        guard clientSocket >= 0 else { return }
        shutdown(clientSocket, SHUT_RDWR)
        clientSocket = -1
    }

    private func cancelReading() {
        clientLock.lock()
        let source = readSource
        clientLock.unlock()
        source?.cancel()
    }

    private func handleReadEvent(_ fd: Int32) {
        while true {
            // MSG_DONTWAIT: the socket itself stays blocking for the writer.
            let n = frameReader.fill { space, count in
                let received = recv(fd, space, count, MSG_DONTWAIT)
                return received < 0 ? -Int(errno) : received
            }
            if n == -Int(EINTR) { continue }
            if n == -Int(EAGAIN) { return }
            guard n > 0, processFrames() else {
                cancelReading()
                return
            }
            // The rest of a frame usually follows at once; asking for it here
            // saves a trip through the event queue per few KiB.
            if frameReader.missingBytes == 0 { return }
        }
    }

    /// Returns false when the stream is corrupt.
    private func processFrames() -> Bool {
        defer { frameReader.reclaim() }
        while true {
            switch frameReader.next() {
            case .needMoreData:
                return true

            case .tooLarge(let length):
                Log.error("Frame too large: \(length) bytes, disconnecting")
                return false

            case .frame(let body):
                // Decoding copies what the message keeps, so `body` may be
                // reused afterwards.
                let bytes: Data
                if let base = body.baseAddress {
                    bytes = Data(bytesNoCopy: base, count: body.count, deallocator: .none)
                } else {
                    bytes = Data()
                }
                do {
                    let message = try Leviathan_HelperMessage(serializedBytes: bytes)
                    self.onMessage?(message)
                } catch {
                    Log.error("Failed to parse message: \(error)")
                }
            }
        }
    }

    /// Writes the length prefix and `payload` as one frame, whatever the
    /// kernel accepts per call. Returns 0 or the errno of the failure.
    private static func writeFrame(_ payload: Data, to fd: Int32) -> Int32 {
        var length = UInt32(payload.count).littleEndian
        return withUnsafeBytes(of: &length) { header in
            payload.withUnsafeBytes { (body: UnsafeRawBufferPointer) -> Int32 in
                var parts = [
                    iovec(iov_base: UnsafeMutableRawPointer(mutating: header.baseAddress),
                          iov_len: header.count),
                    iovec(iov_base: UnsafeMutableRawPointer(mutating: body.baseAddress),
                          iov_len: body.count),
                ]
                while let first = parts.first {
                    if first.iov_len == 0 {
                        parts.removeFirst()
                        continue
                    }
                    let n = writev(fd, parts, Int32(parts.count))
                    if n < 0 {
                        let code = errno
                        if code == EINTR { continue }
                        return code
                    }
                    if n == 0 { return EPIPE }
                    var left = n
                    while left > 0, let front = parts.first {
                        if left >= front.iov_len {
                            left -= front.iov_len
                            parts.removeFirst()
                        } else {
                            parts[0].iov_base = front.iov_base.advanced(by: left)
                            parts[0].iov_len = front.iov_len - left
                            left = 0
                        }
                    }
                }
                return 0
            }
        }
    }
}

// MARK: - Errors

enum SocketError: Error, CustomStringConvertible {
    case createFailed(errno: Int32)
    case bindFailed(errno: Int32)
    case listenFailed(errno: Int32)
    case pathTooLong

    var description: String {
        switch self {
        case .createFailed(let e): return "Failed to create socket: \(String(cString: strerror(e)))"
        case .bindFailed(let e): return "Failed to bind socket: \(String(cString: strerror(e)))"
        case .listenFailed(let e): return "Failed to listen on socket: \(String(cString: strerror(e)))"
        case .pathTooLong: return "Socket path exceeds maximum length"
        }
    }
}
