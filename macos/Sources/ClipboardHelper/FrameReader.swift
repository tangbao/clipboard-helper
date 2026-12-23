import Foundation

/// Reassembles length-prefixed frames (4-byte little-endian length + body)
/// from a byte stream without copying each frame out.
///
/// Not thread-safe: SocketServer uses it only on its read queue.
final class FrameReader {
    /// Longer frames are treated as a corrupt stream.
    static let maxFrameLength = 64 * 1024 * 1024
    /// Least free space offered to a read.
    static let readSize = 64 * 1024
    /// Above this the buffer is given back once the big frame is consumed.
    /// Leaves room for the 1 MiB chunk replies peers may send.
    static let retainedCapacity = 1024 * 1024 + 2 * readSize

    private static let headerSize = 4
    private static let baseCapacity = 2 * readSize

    enum Next {
        /// The body of one frame. Points into the reader's buffer: valid
        /// until the next `fill` or `reclaim`.
        case frame(UnsafeMutableRawBufferPointer)
        case needMoreData
        case tooLarge(UInt32)
    }

    private var storage: UnsafeMutableRawPointer
    private(set) var capacity: Int
    private var start = 0
    private var end = 0

    init() {
        capacity = Self.baseCapacity
        storage = UnsafeMutableRawPointer.allocate(byteCount: capacity, alignment: 16)
    }

    deinit {
        storage.deallocate()
    }

    /// Bytes received but not yet returned by `next`.
    var bufferedCount: Int { end - start }

    /// How many bytes the frame at the front still needs, 0 when nothing is
    /// buffered or that frame is complete.
    var missingBytes: Int {
        guard bufferedCount > 0 else { return 0 }
        guard bufferedCount >= Self.headerSize else { return Self.headerSize - bufferedCount }
        return max(0, Self.headerSize + min(Int(frontLength), Self.maxFrameLength) - bufferedCount)
    }

    /// Hands `read` free space at the end of the buffer. `read` returns how
    /// many bytes it stored there; 0 and negative values are passed through.
    func fill(_ read: (UnsafeMutableRawPointer, Int) -> Int) -> Int {
        makeRoom(for: max(Self.readSize, missingBytes))
        let count = read(storage + end, capacity - end)
        if count > 0 { end += count }
        return count
    }

    func next() -> Next {
        guard bufferedCount >= Self.headerSize else { return .needMoreData }
        let length = frontLength
        guard Int(length) <= Self.maxFrameLength else { return .tooLarge(length) }
        guard bufferedCount >= Self.headerSize + Int(length) else { return .needMoreData }
        let body = UnsafeMutableRawBufferPointer(
            start: storage + start + Self.headerSize, count: Int(length))
        start += Self.headerSize + Int(length)
        return .frame(body)
    }

    /// Call once `next` has returned everything it can: forgets consumed
    /// bytes and gives a buffer that one huge frame blew up back.
    func reclaim() {
        if start == end {
            start = 0
            end = 0
        }
        if capacity > Self.retainedCapacity,
           bufferedCount + max(Self.readSize, missingBytes) <= Self.baseCapacity {
            reallocate(capacity: Self.baseCapacity)
        }
    }

    // MARK: - Private

    /// Length prefix of the frame at the front; needs 4 buffered bytes.
    private var frontLength: UInt32 {
        UInt32(littleEndian: (storage + start).loadUnaligned(as: UInt32.self))
    }

    private func makeRoom(for wanted: Int) {
        if capacity - end >= wanted { return }
        if capacity - bufferedCount >= wanted {
            memmove(storage, storage + start, bufferedCount)
            end -= start
            start = 0
            return
        }
        // The extra readSize keeps later reads for this frame from having
        // to grow the buffer again just before its end.
        reallocate(capacity: bufferedCount + wanted + Self.readSize)
    }

    private func reallocate(capacity newCapacity: Int) {
        let fresh = UnsafeMutableRawPointer.allocate(byteCount: newCapacity, alignment: 16)
        let count = bufferedCount
        fresh.copyMemory(from: storage + start, byteCount: count)
        storage.deallocate()
        storage = fresh
        capacity = newCapacity
        start = 0
        end = count
    }
}
