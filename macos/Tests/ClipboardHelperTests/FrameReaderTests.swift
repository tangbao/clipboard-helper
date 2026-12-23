import XCTest
@testable import ClipboardHelper

final class FrameReaderTests: XCTestCase {

    private func frame(_ body: Data) -> Data {
        var length = UInt32(body.count).littleEndian
        var out = Data(bytes: &length, count: 4)
        out.append(body)
        return out
    }

    /// Feeds `bytes` in one read as far as the reader has room for it.
    private func feed(_ reader: FrameReader, _ bytes: Data) -> [Data] {
        var frames: [Data] = []
        var rest = bytes
        while !rest.isEmpty {
            let taken = reader.fill { space, room in
                let count = min(room, rest.count)
                rest.withUnsafeBytes { space.copyMemory(from: $0.baseAddress!, byteCount: count) }
                return count
            }
            rest = Data(rest.dropFirst(taken))
            frames.append(contentsOf: drain(reader))
        }
        return frames
    }

    private func drain(_ reader: FrameReader) -> [Data] {
        defer { reader.reclaim() }
        var frames: [Data] = []
        while case .frame(let body) = reader.next() {
            frames.append(Data(body))
        }
        return frames
    }

    func testFramesSplitAtEveryBoundary() {
        let bodies = [Data("first".utf8), Data(), Data([0xFF]), TestHelpers.payload(byteCount: 40)]
        let stream = bodies.reduce(Data()) { $0 + frame($1) }
        for split in 0...stream.count {
            let reader = FrameReader()
            let got = feed(reader, stream.subdata(in: 0..<split))
                + feed(reader, stream.subdata(in: split..<stream.count))
            XCTAssertEqual(got, bodies, "split at \(split)")
            XCTAssertEqual(reader.bufferedCount, 0)
        }
    }

    func testFramesFedOneByteAtATime() {
        let bodies = (0..<20).map { TestHelpers.payload(byteCount: $0) }
        let stream = bodies.reduce(Data()) { $0 + frame($1) }
        let reader = FrameReader()
        var got: [Data] = []
        for byte in stream { got += feed(reader, Data([byte])) }
        XCTAssertEqual(got, bodies)
    }

    func testManySmallFramesDoNotGrowTheBuffer() {
        let bodies = (0..<20_000).map { TestHelpers.payload(byteCount: 1 + $0 % 50) }
        let stream = bodies.reduce(into: Data()) { $0.append(frame($1)) }
        let reader = FrameReader()
        let initial = reader.capacity
        XCTAssertEqual(feed(reader, stream), bodies)
        XCTAssertEqual(reader.capacity, initial)
    }

    func testHugeFrameFollowedBySmallOnesGivesTheMemoryBack() {
        let huge = TestHelpers.payload(byteCount: 5 * 1024 * 1024 + 3)
        let small = (0..<10).map { TestHelpers.payload(byteCount: $0 * 7) }
        let reader = FrameReader()
        let initial = reader.capacity

        XCTAssertEqual(feed(reader, frame(huge).dropLast()), [])
        XCTAssertGreaterThan(reader.capacity, huge.count)

        let tail = small.reduce(into: Data([huge[huge.count - 1]])) { $0.append(frame($1)) }
        XCTAssertEqual(feed(reader, tail), [huge] + small)
        XCTAssertEqual(reader.capacity, initial)
    }

    func testChunkSizedFramesKeepOneBuffer() {
        let reader = FrameReader()
        let body = TestHelpers.payload(byteCount: 256 * 1024)
        XCTAssertEqual(feed(reader, frame(body)).count, 1)
        let grown = reader.capacity
        for _ in 0..<20 {
            XCTAssertEqual(feed(reader, frame(body)), [body])
        }
        XCTAssertEqual(reader.capacity, grown)
    }

    func testMissingBytes() {
        let reader = FrameReader()
        XCTAssertEqual(reader.missingBytes, 0)
        let bytes = frame(Data("abcdef".utf8))
        _ = feed(reader, bytes.prefix(3))
        XCTAssertEqual(reader.missingBytes, 1)
        _ = feed(reader, bytes.subdata(in: 3..<6))
        XCTAssertEqual(reader.missingBytes, 4)
        XCTAssertEqual(feed(reader, bytes.subdata(in: 6..<10)).count, 1)
        XCTAssertEqual(reader.missingBytes, 0)
    }

    func testFrameLengthLimit() {
        let reader = FrameReader()
        var length = UInt32(FrameReader.maxFrameLength).littleEndian
        _ = feed(reader, Data(bytes: &length, count: 4))
        guard case .needMoreData = reader.next() else {
            return XCTFail("a frame of exactly the maximum length must be accepted")
        }

        let other = FrameReader()
        length = UInt32(FrameReader.maxFrameLength + 1).littleEndian
        _ = feed(other, Data(bytes: &length, count: 4))
        guard case .tooLarge = other.next() else {
            return XCTFail("a longer frame must be refused")
        }
    }
}
