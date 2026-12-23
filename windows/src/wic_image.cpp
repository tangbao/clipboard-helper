#include "wic_image.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace leviathan::clipboard_helper {

namespace {

using Microsoft::WRL::ComPtr;

// Lazy singleton factory. WIC creation is cheap but COM marshaling sets up
// a few thread-affine resources on first call; caching avoids paying that
// per clipboard op. The factory pointer is per-thread-of-call because
// WICImagingFactory is registered as InProc + apartment-threaded — and we
// always use it from the same STA worker thread.
//
// Lifetime caveat: thread_local destructors run *after* OleUninitialize
// in our STA worker because OleUninitialize is called by ThreadMain's
// own logic before the C++ runtime tears down thread_local storage.
// Releasing a COM interface against a deinitialized apartment is UB, so
// callers must invoke ResetWicFactoryForThread() before OleUninitialize.
ComPtr<IWICImagingFactory>& Factory() {
    static thread_local ComPtr<IWICImagingFactory> g_factory;
    if (g_factory == nullptr) {
        const HRESULT hr = ::CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(g_factory.GetAddressOf()));
        if (FAILED(hr)) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "CoCreateInstance(WICImagingFactory) failed: hr=0x%08lx", hr);
            LH_LOG_ERROR(buf);
        }
    }
    return g_factory;
}

bool IsOpaque(const std::uint8_t* bgra, std::size_t pixel_count) {
    for (std::size_t i = 0; i < pixel_count; ++i) {
        if (bgra[i * 4 + 3] != 0xFF) return false;
    }
    return true;
}

// Hands the pixels to the encoder, dropping alpha in strips when `opaque`.
bool WriteRows(IWICBitmapFrameEncode* frame, const std::uint8_t* bgra,
               int width, int height, bool opaque) {
    const UINT src_stride = static_cast<UINT>(width) * 4;
    if (!opaque) {
        return SUCCEEDED(frame->WritePixels(static_cast<UINT>(height), src_stride,
                                            src_stride * static_cast<UINT>(height),
                                            const_cast<BYTE*>(bgra)));
    }
    constexpr int kStripRows = 64;
    const UINT stride = (static_cast<UINT>(width) * 3 + 3) & ~3u;
    std::vector<std::uint8_t> strip(static_cast<std::size_t>(stride) * kStripRows);
    for (int y = 0; y < height; y += kStripRows) {
        const int rows = (std::min)(kStripRows, height - y);
        for (int r = 0; r < rows; ++r) {
            const std::uint8_t* src = bgra + static_cast<std::size_t>(y + r) * src_stride;
            std::uint8_t* dst = strip.data() + static_cast<std::size_t>(r) * stride;
            for (int x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 4 + 0];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 2];
            }
        }
        if (FAILED(frame->WritePixels(static_cast<UINT>(rows), stride,
                                      stride * static_cast<UINT>(rows), strip.data()))) {
            return false;
        }
    }
    return true;
}

}  // namespace

void ResetWicFactoryForThread() {
    Factory().Reset();
}

bool PngToBgra(const std::uint8_t* data, std::size_t len, BgraImage& out) {
    const bool ok = DecodeToBgra(data, len, [&out](int width, int height) {
        out.width  = width;
        out.height = height;
        out.pixels.resize(static_cast<std::size_t>(width) * height * 4);
        return out.pixels.data();
    });
    if (!ok) out.pixels.clear();
    return ok;
}

bool DecodeToBgra(const std::uint8_t* data, std::size_t len, const PixelAllocator& alloc) {
    auto& factory = Factory();
    if (factory == nullptr) return false;

    // Wrap the PNG bytes in an IWICStream. The Win32 layer copies them
    // internally so we don't have to keep `data` alive past this call.
    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(stream.GetAddressOf());
    if (FAILED(hr)) {
        LH_LOG_ERROR("WIC CreateStream failed");
        return false;
    }
    hr = stream->InitializeFromMemory(
        const_cast<std::uint8_t*>(data), static_cast<DWORD>(len));
    if (FAILED(hr)) {
        LH_LOG_ERROR("WIC stream InitializeFromMemory failed");
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(
        stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad,
        decoder.GetAddressOf());
    if (FAILED(hr)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "WIC CreateDecoderFromStream failed: hr=0x%08lx", hr);
        LH_LOG_WARN(buf);
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (FAILED(hr)) return false;

    UINT width = 0, height = 0;
    hr = frame->GetSize(&width, &height);
    if (FAILED(hr) || width == 0 || height == 0) return false;
    if (width > static_cast<UINT>(kMaxImageDimension) ||
        height > static_cast<UINT>(kMaxImageDimension)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "PngToBgra: rejecting oversized image %ux%u (cap=%d)",
                      width, height, kMaxImageDimension);
        LH_LOG_WARN(buf);
        return false;
    }

    // Convert into a canonical 32bpp BGRA layout, mirroring the format the
    // DIB encoder will expect later.
    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr)) return false;
    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        LH_LOG_WARN("WIC FormatConverter Initialize failed");
        return false;
    }

    const UINT stride = width * 4;
    std::uint8_t* pixels = alloc(static_cast<int>(width), static_cast<int>(height));
    if (pixels == nullptr) return false;
    // stride * height is at most 2^30 (kMaxImageDimension).
    hr = converter->CopyPixels(nullptr, stride, stride * height, pixels);
    if (FAILED(hr)) {
        LH_LOG_WARN("WIC CopyPixels failed");
        return false;
    }
    return true;
}

bool BgraToPng(const BgraImage& in, std::vector<std::uint8_t>& out_png) {
    if (in.width <= 0 || in.height <= 0 ||
        in.pixels.size() != static_cast<std::size_t>(in.width) * in.height * 4) {
        return false;
    }
    return BgraToPng(in.pixels.data(), in.width, in.height, out_png);
}

bool BgraToPng(const std::uint8_t* pixels, int width, int height,
               std::vector<std::uint8_t>& out_png) {
    if (width <= 0 || height <= 0 || pixels == nullptr) {
        return false;
    }
    if (width > kMaxImageDimension || height > kMaxImageDimension) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "BgraToPng: rejecting oversized image %dx%d (cap=%d)",
                      width, height, kMaxImageDimension);
        LH_LOG_WARN(buf);
        return false;
    }
    auto& factory = Factory();
    if (factory == nullptr) return false;

    // Encode into an in-memory IStream so we don't need a temp file.
    ComPtr<IStream> stream;
    HRESULT hr = ::CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf());
    if (FAILED(hr) || stream == nullptr) {
        LH_LOG_ERROR("CreateStreamOnHGlobal failed");
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    if (FAILED(hr)) {
        LH_LOG_ERROR("WIC CreateEncoder(PNG) failed");
        return false;
    }
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame_enc;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(frame_enc.GetAddressOf(), props.GetAddressOf());
    if (FAILED(hr)) return false;
    hr = frame_enc->Initialize(props.Get());
    if (FAILED(hr)) return false;

    hr = frame_enc->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
    if (FAILED(hr)) return false;

    // A screenshot has no transparency: leaving the constant alpha channel
    // out gives the compressor a quarter less to work through.
    const bool opaque = IsOpaque(pixels, static_cast<std::size_t>(width) * height);
    const WICPixelFormatGUID want = opaque ? GUID_WICPixelFormat24bppBGR
                                           : GUID_WICPixelFormat32bppBGRA;
    WICPixelFormatGUID fmt = want;
    hr = frame_enc->SetPixelFormat(&fmt);
    // The encoder may substitute a format; the bytes would not match it.
    if (FAILED(hr) || !IsEqualGUID(fmt, want)) return false;

    if (!WriteRows(frame_enc.Get(), pixels, width, height, opaque)) {
        LH_LOG_WARN("WIC WritePixels failed");
        return false;
    }
    hr = frame_enc->Commit();
    if (FAILED(hr)) return false;
    hr = encoder->Commit();
    if (FAILED(hr)) return false;

    // Pull the encoded bytes out of the HGLOBAL-backed IStream.
    HGLOBAL hg = nullptr;
    hr = ::GetHGlobalFromStream(stream.Get(), &hg);
    if (FAILED(hr) || hg == nullptr) {
        LH_LOG_ERROR("GetHGlobalFromStream failed");
        return false;
    }
    // GlobalSize is the allocation, which the stream grows ahead of the data.
    STATSTG stat{};
    hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr)) return false;
    const SIZE_T size = static_cast<SIZE_T>(stat.cbSize.QuadPart);
    auto* src = static_cast<const std::uint8_t*>(::GlobalLock(hg));
    if (src == nullptr) {
        LH_LOG_ERROR("GlobalLock on PNG buffer failed");
        return false;
    }
    out_png.assign(src, src + size);
    ::GlobalUnlock(hg);
    return true;
}

}  // namespace leviathan::clipboard_helper
