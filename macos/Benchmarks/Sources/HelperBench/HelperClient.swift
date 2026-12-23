import Darwin
import Foundation
import SwiftProtobuf

struct BenchError: Error, CustomStringConvertible {
    let description: String
    init(_ description: String) { self.description = description }
}

func nowMs() -> Double {
    Double(DispatchTime.now().uptimeNanoseconds) / 1_000_000
}

/// The process under test. Only one runs at a time.
enum Child {
    private static let lock = NSLock()
    private static var current: Process?
    private static var interrupted = false

    static func launch(_ process: Process) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !interrupted else { throw BenchError("interrupted") }
        try process.run()
        current = process
    }

    /// Returns when the process is gone.
    static func stop(_ process: Process) {
        guard process.isRunning else { return }
        process.terminate()
        let deadline = Date().addingTimeInterval(3)
        while process.isRunning && Date() < deadline { usleep(2000) }
        if process.isRunning { kill(process.processIdentifier, SIGKILL) }
        while process.isRunning { usleep(2000) }
    }

    /// Stops the running process and lets no other start.
    static func interrupt() {
        lock.lock()
        interrupted = true
        let process = current
        lock.unlock()
        if let process { stop(process) }
    }

    /// Once interrupted, the signal handler cleans up and exits. The main
    /// thread must not get in its way.
    static func waitForExitIfInterrupted() {
        lock.lock()
        let isInterrupted = interrupted
        lock.unlock()
        while isInterrupted { Thread.sleep(forTimeInterval: 1) }
    }
}

/// One running helper (or download host) process and the parent's end of its
/// socket.
final class HelperClient {
    private static var serial = 0
    private static let replyTimeout: TimeInterval = 30

    private let process = Process()
    private let socketPath: String
    /// Closed only by `disconnect`, once the reader thread is done with it.
    private var fd: Int32 = -1
    private let readerDone = DispatchSemaphore(value: 0)

    /// Held while writing to `fd` and while changing it.
    private let sendLock = NSLock()
    /// Guards everything below; filled by the reader thread.
    private let inbox = NSCondition()
    private var frames: [Data] = []
    private var isClosed = false
    private var handler: ((Data) -> Bool)?

    init(executable: String, arguments: [String], verbose: Bool) throws {
        Self.serial += 1
        // Short: sun_path holds 104 bytes.
        socketPath = "/tmp/helper-bench-\(getpid())-\(Self.serial).sock"
        process.executableURL = URL(fileURLWithPath: executable)
        process.arguments = ["--socket", socketPath] + arguments
        process.standardInput = FileHandle.nullDevice
        if !verbose {
            process.standardOutput = FileHandle.nullDevice
            process.standardError = FileHandle.nullDevice
        }
        try Child.launch(process)
        do {
            fd = try connect()
            let descriptor = fd
            Thread { [weak self, readerDone] in
                HelperClient.readFrames(descriptor) { frame in self?.receive(frame) }
                readerDone.signal()
            }.start()
            _ = try expect(.ready)
        } catch {
            Child.stop(process)
            disconnect()
            throw error
        }
    }

    /// Ends the process.
    func shutDown() {
        var message = Leviathan_HelperMessage()
        message.type = .shutdown
        try? send(message)
        let deadline = Date().addingTimeInterval(3)
        while process.isRunning && Date() < deadline { usleep(2000) }
        Child.stop(process)
        disconnect()
    }

    private func disconnect() {
        if fd >= 0 {
            // Unblocks the reader thread and a send in progress.
            shutdown(fd, SHUT_RDWR)
            readerDone.wait()
            sendLock.lock()
            close(fd)
            fd = -1
            sendLock.unlock()
        }
        unlink(socketPath)
    }

    // MARK: - Sending

    static func encode(_ message: Leviathan_HelperMessage) throws -> Data {
        let body = try message.serializedData()
        var length = UInt32(body.count).littleEndian
        var frame = Data(bytes: &length, count: 4)
        frame.append(body)
        return frame
    }

    func send(_ message: Leviathan_HelperMessage) throws {
        try send(encoded: HelperClient.encode(message))
    }

    /// Sends complete frames. Callable from any thread.
    func send(encoded bytes: Data) throws {
        sendLock.lock()
        defer { sendLock.unlock() }
        try bytes.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
            guard let base = raw.baseAddress else { return }
            var sent = 0
            while sent < raw.count {
                let n = write(fd, base + sent, raw.count - sent)
                if n < 0 && errno == EINTR { continue }
                guard n > 0 else { throw BenchError("write failed, errno \(errno)") }
                sent += n
            }
        }
    }

    // MARK: - Receiving

    /// `handler` sees every frame on the reader thread; frames it returns
    /// false for go to `expect`.
    func setHandler(_ newHandler: ((Data) -> Bool)?) {
        inbox.lock()
        handler = newHandler
        inbox.unlock()
    }

    /// Next frame of `type`; others in front of it are dropped.
    func expect(_ type: Leviathan_HelperMessageType) throws -> Data {
        let deadline = Date().addingTimeInterval(Self.replyTimeout)
        inbox.lock()
        defer { inbox.unlock() }
        while true {
            while !frames.isEmpty {
                let frame = frames.removeFirst()
                if HelperClient.type(of: frame) == type.rawValue { return frame }
            }
            if isClosed { throw BenchError("the helper closed the connection while waiting for \(type)") }
            if !inbox.wait(until: deadline) { throw BenchError("no \(type) within \(Self.replyTimeout) s") }
        }
    }

    static func decode(_ frame: Data) throws -> Leviathan_HelperMessage {
        try Leviathan_HelperMessage(serializedBytes: frame)
    }

    /// The message type without decoding the frame. It is field 1, so the
    /// frame starts with its tag and value.
    static func type(of frame: Data) -> Int {
        let start = frame.prefix(2)
        guard start.count == 2, start.first == 0x08, let value = start.last else { return 0 }
        return Int(value)
    }

    // MARK: - Private

    private func receive(_ frame: Data?) {
        inbox.lock()
        let handler = self.handler
        inbox.unlock()
        if let frame, handler?(frame) == true { return }
        inbox.lock()
        if let frame {
            frames.append(frame)
        } else {
            isClosed = true
        }
        inbox.signal()
        inbox.unlock()
    }

    /// Reports every frame, then nil at the end of the stream.
    private static func readFrames(_ fd: Int32, _ report: (Data?) -> Void) {
        while true {
            var length: UInt32 = 0
            let gotHeader = withUnsafeMutableBytes(of: &length) { readFully(fd, $0) }
            guard gotHeader else { break }
            var body = Data(count: Int(UInt32(littleEndian: length)))
            guard body.withUnsafeMutableBytes({ readFully(fd, $0) }) else { break }
            report(body)
        }
        report(nil)
    }

    private static func readFully(_ fd: Int32, _ target: UnsafeMutableRawBufferPointer) -> Bool {
        guard let base = target.baseAddress else { return true }
        var filled = 0
        while filled < target.count {
            let n = read(fd, base + filled, target.count - filled)
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { return false }
            filled += n
        }
        return true
    }

    private func connect() throws -> Int32 {
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        let path = socketPath.utf8CString
        guard path.count <= MemoryLayout.size(ofValue: address.sun_path) else {
            throw BenchError("socket path too long")
        }
        withUnsafeMutableBytes(of: &address.sun_path) { target in
            path.withUnsafeBytes { target.copyMemory(from: $0) }
        }

        let deadline = Date().addingTimeInterval(10)
        while Date() < deadline {
            guard process.isRunning else {
                throw BenchError("the process exited with status \(process.terminationStatus) at startup")
            }
            let descriptor = socket(AF_UNIX, SOCK_STREAM, 0)
            guard descriptor >= 0 else { throw BenchError("socket failed, errno \(errno)") }
            let result = withUnsafePointer(to: &address) { pointer in
                pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
                }
            }
            if result == 0 {
                var on: Int32 = 1
                setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
                // The send buffer stays at the system default, as in leviathan
                // and shen.
                return descriptor
            }
            close(descriptor)
            usleep(5000)
        }
        throw BenchError("the process did not open its socket")
    }
}
