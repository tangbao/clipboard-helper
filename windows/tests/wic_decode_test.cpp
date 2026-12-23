// wic_image decode/encode unit tests — exercise PngToBgra / BgraToPng,
// the WIC image conversion the clipboard image path depends on.
//
// The existing wic_image_test.cpp lives in the pure-logic test exe and
// deliberately covers only BuildCfDibV5Payload (pure byte layout) because
// the WIC functions need a live COM apartment. This dedicated exe supplies
// exactly that: main() initialises COM (apartment-threaded, matching the
// production StaWorker) once around the whole run, then resets the cached
// thread_local IWICImagingFactory before CoUninitialize — the ordering
// wic_image.h documents as mandatory (releasing a COM interface against a
// torn-down apartment is UB).
//
// Strategy: round-trip a known BGRA image through BgraToPng → PngToBgra and
// assert byte-exact pixels (PNG is lossless and WIC uses straight, non-
// premultiplied alpha, so even a fully-transparent pixel's hidden RGB
// survives). Plus the decode error paths: garbage, empty/null, truncated.

#include "test_lite.h"
#include "wic_image.h"

#include <windows.h>
#include <objbase.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ch = leviathan::clipboard_helper;

namespace {

// 2x2, top-down, 32bpp BGRA. Distinct non-symmetric pixels catch a
// transposed or channel-swapped decode; the third pixel is fully
// transparent yet carries non-zero colour to prove the lossless round
// trip preserves hidden RGB (WIC never clobbers it the way WebP's
// exact=0 encoder would).
ch::BgraImage MakeSampleBgra() {
    ch::BgraImage img;
    img.width  = 2;
    img.height = 2;
    img.pixels = {
        // B     G     R     A
        0x10, 0x20, 0x30, 0xFF,   // opaque
        0x40, 0x50, 0x60, 0x80,   // half alpha
        0x70, 0x80, 0x90, 0x00,   // transparent, non-zero colour
        0xA0, 0xB0, 0xC0, 0x40,
    };
    return img;
}

}  // namespace

TEST(WicImage, BgraToPngEmitsPngSignature) {
    const ch::BgraImage src = MakeSampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));
    ASSERT_TRUE(png.size() > 8);
    // PNG magic number: 89 50 4E 47 0D 0A 1A 0A.
    const std::uint8_t sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(static_cast<int>(png[static_cast<std::size_t>(i)]),
                  static_cast<int>(sig[i]));
    }
}

TEST(WicImage, RoundTripPreservesPixelsAndDimensions) {
    const ch::BgraImage src = MakeSampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));

    ch::BgraImage dec;
    ASSERT_TRUE(ch::PngToBgra(png.data(), png.size(), dec));
    EXPECT_EQ(dec.width, src.width);
    EXPECT_EQ(dec.height, src.height);
    ASSERT_EQ(dec.pixels.size(), src.pixels.size());
    EXPECT_TRUE(dec.pixels == src.pixels);
}

TEST(WicImage, PngToBgraRejectsGarbageBytes) {
    const std::vector<std::uint8_t> junk = {0x00, 0x01, 0x02, 0x03, 0x04,
                                            'n', 'o', 't', 'p', 'n', 'g'};
    ch::BgraImage out;
    EXPECT_FALSE(ch::PngToBgra(junk.data(), junk.size(), out));
}

TEST(WicImage, PngToBgraRejectsEmptyAndNull) {
    ch::BgraImage out;
    EXPECT_FALSE(ch::PngToBgra(nullptr, 0, out));
    const std::vector<std::uint8_t> empty;
    EXPECT_FALSE(ch::PngToBgra(empty.data(), empty.size(), out));
}

TEST(WicImage, PngToBgraRejectsTruncatedStream) {
    const ch::BgraImage src = MakeSampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));
    ASSERT_TRUE(png.size() > 16);
    // Keep the signature + IHDR but lop off IDAT/IEND.
    png.resize(png.size() / 2);
    ch::BgraImage out;
    EXPECT_FALSE(ch::PngToBgra(png.data(), png.size(), out));
}

// ─── 24bpp for opaque images, 32bpp for the rest ──────────────────────────

namespace {

// Noise, so a shifted row or a swapped channel cannot go unnoticed.
ch::BgraImage MakeNoise(int width, int height, bool opaque) {
    ch::BgraImage img;
    img.width  = width;
    img.height = height;
    img.pixels.resize(static_cast<std::size_t>(width) * height * 4);
    std::uint32_t x = 0x12345678u + static_cast<std::uint32_t>(width * 31 + height);
    for (std::size_t i = 0; i < img.pixels.size(); ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        img.pixels[i] = (opaque && i % 4 == 3) ? std::uint8_t{0xFF}
                                               : static_cast<std::uint8_t>(x >> 24);
    }
    return img;
}

std::uint32_t BigEndian32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | p[3];
}

// Length of the PNG up to the end of its IEND chunk, 0 if it is malformed.
std::size_t PngLength(const std::vector<std::uint8_t>& png) {
    std::size_t at = 8;
    while (at + 12 <= png.size()) {
        const std::size_t next = at + 12 + BigEndian32(&png[at]);
        if (next > png.size()) return 0;
        if (std::memcmp(&png[at + 4], "IEND", 4) == 0) return next;
        at = next;
    }
    return 0;
}

// IHDR colour type: 2 is RGB, 6 is RGBA.
int PngColorType(const std::vector<std::uint8_t>& png) {
    if (png.size() < 33 || png[24] != 8) return -1;  // bit depth must be 8
    return png[25];
}

void ExpectRoundTrip(const ch::BgraImage& src, int color_type) {
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));
    EXPECT_EQ(PngColorType(png), color_type);
    EXPECT_EQ(PngLength(png), png.size());
    ch::BgraImage dec;
    ASSERT_TRUE(ch::PngToBgra(png.data(), png.size(), dec));
    EXPECT_EQ(dec.width, src.width);
    EXPECT_EQ(dec.height, src.height);
    if (dec.pixels != src.pixels) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "pixels differ for " + std::to_string(src.width) + "x" +
                                std::to_string(src.height));
    }
}

// Rows are encoded in strips of 64; widths cover every 24bpp row padding.
const int kWidths[]  = {1, 2, 3, 4, 5, 101};
const int kHeights[] = {1, 2, 63, 64, 65, 127, 128, 129, 200};

}  // namespace

TEST(WicImage, OpaqueImagesRoundTripAs24Bit) {
    for (const int w : kWidths) {
        for (const int h : kHeights) ExpectRoundTrip(MakeNoise(w, h, true), 2);
    }
}

TEST(WicImage, ImagesWithAlphaRoundTripAs32Bit) {
    for (const int w : kWidths) {
        for (const int h : kHeights) {
            auto img = MakeNoise(w, h, false);
            img.pixels[3] = 0x7F;  // noise alone could be opaque at 1x1
            ExpectRoundTrip(img, 6);
        }
    }
}

TEST(WicImage, OneTranslucentPixelAnywhereKeepsAlpha) {
    const int         w      = 13;
    const int         h      = 130;
    const std::size_t pixels = static_cast<std::size_t>(w) * h;
    for (const std::size_t at : {std::size_t{0}, std::size_t{w}, pixels / 2, pixels - 1}) {
        for (const std::uint8_t alpha : {std::uint8_t{0}, std::uint8_t{254}}) {
            auto img = MakeNoise(w, h, true);
            img.pixels[at * 4 + 3] = alpha;
            ExpectRoundTrip(img, 6);
        }
    }
}

TEST(WicImage, PngEndsAtItsLastChunk) {
    // The output is copied from a growable memory stream; no spare memory may
    // follow the image. (On Windows 11 26100 no spare showed at these sizes.)
    for (const int side : {1, 10, 33, 100, 257, 700}) {
        for (const bool opaque : {true, false}) {
            std::vector<std::uint8_t> png;
            ASSERT_TRUE(ch::BgraToPng(MakeNoise(side, side, opaque), png));
            EXPECT_EQ(PngLength(png), png.size());
        }
    }
}

TEST(WicImage, BgraToPngRejectsAPixelBufferOfTheWrongSize) {
    std::vector<std::uint8_t> png;
    auto img = MakeNoise(8, 8, true);
    img.pixels.pop_back();
    EXPECT_FALSE(ch::BgraToPng(img, png));
    img.pixels.resize(8 * 8 * 4 + 4);
    EXPECT_FALSE(ch::BgraToPng(img, png));
    EXPECT_FALSE(ch::BgraToPng(nullptr, 8, 8, png));
}

// ─── DecodeToBgra ─────────────────────────────────────────────────────────

TEST(WicImage, DecodeWritesExactlyTheCallersPixels) {
    const auto src = MakeNoise(7, 65, false);
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));
    std::vector<std::uint8_t> out(src.pixels.size() + 32, 0xCD);
    int calls = 0, width = 0, height = 0;
    ASSERT_TRUE(ch::DecodeToBgra(png.data(), png.size(), [&](int w, int h) {
        ++calls;
        width  = w;
        height = h;
        return out.data() + 16;
    }));
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(width, 7);
    EXPECT_EQ(height, 65);
    EXPECT_EQ(std::memcmp(out.data() + 16, src.pixels.data(), src.pixels.size()), 0);
    for (std::size_t i = 0; i < 16; ++i) {
        EXPECT_EQ(static_cast<int>(out[i]), 0xCD);
        EXPECT_EQ(static_cast<int>(out[out.size() - 1 - i]), 0xCD);
    }
}

TEST(WicImage, DecodeGivesUpWhenThereIsNoMemory) {
    const auto src = MakeNoise(16, 16, true);
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(src, png));
    int calls = 0;
    EXPECT_FALSE(ch::DecodeToBgra(png.data(), png.size(), [&](int, int) -> std::uint8_t* {
        ++calls;
        return nullptr;
    }));
    EXPECT_EQ(calls, 1);
    // The failure must not affect the next decode on this thread.
    ch::BgraImage dec;
    ASSERT_TRUE(ch::PngToBgra(png.data(), png.size(), dec));
    EXPECT_TRUE(dec.pixels == src.pixels);
}

TEST(WicImage, DecodeAsksForNoMemoryForGarbage) {
    const std::vector<std::uint8_t> junk(64, 0x11);
    int calls = 0;
    EXPECT_FALSE(ch::DecodeToBgra(junk.data(), junk.size(), [&](int, int) -> std::uint8_t* {
        ++calls;
        return nullptr;
    }));
    EXPECT_EQ(calls, 0);
}

// COM must be live for every WIC call above; initialise it once for the
// whole run and reset the cached WIC factory before CoUninitialize (the
// ordering wic_image.h requires). Apartment-threaded matches production.
int main(int argc, char** argv) {
    const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const int rc = ::test_lite::RunAll(argc, argv);
    ch::ResetWicFactoryForThread();
    if (SUCCEEDED(hr)) {
        ::CoUninitialize();
    }
    return rc;
}
