import AppKit

/// The user's clipboard, to be put back after the run.
final class PasteboardSnapshot {
    private let items: [[(NSPasteboard.PasteboardType, Data)]]
    private let lock = NSLock()
    private var isRestored = false

    init() {
        items = (NSPasteboard.general.pasteboardItems ?? []).map { item in
            item.types.compactMap { type in item.data(forType: type).map { (type, $0) } }
        }
    }

    func restore() {
        lock.lock()
        defer { lock.unlock() }
        guard !isRestored else { return }
        isRestored = true
        let pasteboard = NSPasteboard.general
        pasteboard.clearContents()
        let copies = items.filter { !$0.isEmpty }.map { contents -> NSPasteboardItem in
            let item = NSPasteboardItem()
            for (type, data) in contents { item.setData(data, forType: type) }
            return item
        }
        if !copies.isEmpty { pasteboard.writeObjects(copies) }
    }
}

/// A picture that is neither trivial nor impossible to compress.
struct TestImage {
    let width: Int
    let height: Int
    let png: Data

    init(width: Int, height: Int) throws {
        self.width = width
        self.height = height
        guard let bitmap = NSBitmapImageRep(
            bitmapDataPlanes: nil, pixelsWide: width, pixelsHigh: height,
            bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
            colorSpaceName: .deviceRGB, bytesPerRow: width * 4, bitsPerPixel: 32),
            let pixels = bitmap.bitmapData
        else { throw BenchError("cannot create a bitmap") }
        for y in 0..<height {
            for x in 0..<width {
                let pixel = pixels + (y * width + x) * 4
                pixel[0] = UInt8(x * 255 / width)
                pixel[1] = UInt8(y * 255 / height)
                pixel[2] = UInt8((x / 8 * 31 + y / 8 * 17) & 0x3F)
                pixel[3] = 255
            }
        }
        guard let data = bitmap.representation(using: .png, properties: [:]) else {
            throw BenchError("cannot encode the test image")
        }
        png = data
    }

    /// Checks size and a grid of pixels. Not every byte: the formats on the
    /// way may round colors.
    func check(_ data: Data) throws {
        guard let got = NSBitmapImageRep(data: data), let want = NSBitmapImageRep(data: png) else {
            throw BenchError("the result is not an image")
        }
        guard got.pixelsWide == width, got.pixelsHigh == height else {
            throw BenchError("the image is \(got.pixelsWide)x\(got.pixelsHigh), not \(width)x\(height)")
        }
        for row in 0..<16 {
            for column in 0..<16 {
                let x = column * width / 16, y = row * height / 16
                guard let a = got.colorAt(x: x, y: y), let b = want.colorAt(x: x, y: y),
                      abs(a.redComponent - b.redComponent) < 0.05,
                      abs(a.greenComponent - b.greenComponent) < 0.05,
                      abs(a.blueComponent - b.blueComponent) < 0.05
                else { throw BenchError("the image differs at \(x),\(y)") }
            }
        }
    }
}
