#pragma once
//
// clipboard_ops — Win32 clipboard read/write primitives, callable ONLY from
// the StaWorker thread (because OpenClipboard / SetClipboardData require an
// STA + message pump for OLE marshaling to work end-to-end).
//
// Phase 3a covers CF_UNICODETEXT only. Phase 3b will add image (DIB + PNG
// via WIC); Phase 3c adds delayed rendering via WM_RENDERFORMAT; Phase 4
// adds CF_HDROP and CFSTR_FILEDESCRIPTORW.

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "file_source.h"        // FileIdentity
#include "helper_proto.h"
#include "virtual_file_spec.h"  // VirtualFileSpec — input to BuildFileGroupDescriptorPayload

namespace leviathan::clipboard_helper {

// Snapshot of one of the clipboard slots, decoded into native types that
// the dispatcher can re-serialize as a ClipboardData protobuf.
//
// For Files content the snapshot can carry two flavors:
//   * Physical files (CF_HDROP) — file_paths has absolute Win32 paths
//     and virtual_files is empty.
//   * Virtual files (CFSTR_FILEDESCRIPTORW + CFSTR_FILECONTENTS) —
//     virtual_files holds per-file metadata, file_paths is empty. The
//     IDataObject pointer that owns the file streams is parked in
//     virtual_data_object so a later FILE_CHUNK_REQUEST can pull bytes
//     via IDataObject::GetData(CFSTR_FILECONTENTS, lindex).
struct VirtualFileEntry {
    std::wstring  name;
    std::uint64_t size{0};
    std::uint32_t lindex{0};  // formatetc.lindex for CFSTR_FILECONTENTS
};

struct ClipboardSnapshot {
    proto::ClipboardContentType  content_type{proto::ClipboardContentType::Unspecified};
    std::wstring                 text;       // valid when content_type == Text
    std::vector<std::uint8_t>    image_png;  // valid when content_type == Image
    std::vector<std::wstring>    file_paths;
    // Filled by the dispatcher, so that the announced size and the version
    // served later come from one look at the file. Empty or as file_paths.
    std::vector<FileIdentity>    file_stats;
    std::vector<VirtualFileEntry> virtual_files;
    // Caller-owned IDataObject reference (AddRef'd on success). The
    // dispatcher takes ownership and Releases when superseded. Read code
    // sets this *only* when virtual_files is non-empty.
    void*                        virtual_data_object{nullptr};
};

// Returns true when content_type was populated. False means the clipboard
// has nothing we know how to read (empty, or only formats Phase 3a doesn't
// handle yet).
bool ReadClipboard(HWND owner, ClipboardSnapshot& out);

// Write a UTF-16 string to the clipboard. The OS makes its own copy via
// GlobalAlloc + GlobalLock semantics; we transfer ownership of the HGLOBAL
// to the OS and only fail-cleanup if SetClipboardData returns null.
bool WriteClipboardText(HWND owner, const std::wstring& text);

// Write a PNG-encoded image to the clipboard. The PNG bytes are decoded
// via WIC and re-wrapped as CF_DIBV5 because Win32 native clipboard apps
// generally consume DIB, not PNG. The same decoded pixels are also
// published as CF_DIB (standard BITMAPINFOHEADER layout) and the original
// PNG bytes as the registered "PNG" format, so consumers that cannot
// decode CF_DIBV5 or prefer PNG are served too. CF_DIBV5 remains the
// primary slot — its failure still fails the whole write.
bool WriteClipboardImagePng(HWND owner, const std::uint8_t* png, std::size_t png_len);

// Write a list of absolute file paths to the clipboard as CF_HDROP.
// The HGLOBAL layout is the DROPFILES header (with pFiles offset + fWide=TRUE)
// followed by each path as UTF-16 with a NUL terminator, ending with a
// final additional NUL ("double-NUL" terminated list per CF_HDROP spec).
bool WriteClipboardFiles(HWND owner, const std::vector<std::wstring>& paths);

// Build the in-memory CF_HDROP payload (DROPFILES header + UTF-16 path
// list + trailing double-NUL) for `paths`. Pure: no GlobalAlloc / no
// SetClipboardData / no Win32 clipboard interaction.
//
// Returns an empty vector when `paths` is empty — CF_HDROP doesn't have
// a meaningful zero-path representation. Otherwise the returned buffer
// is `sizeof(DROPFILES) + (sum of (path.size()+1) per path) + 1` bytes
// of wchar_t storage, ready to be copied into an HGLOBAL by the caller.
std::vector<std::uint8_t> BuildCfHdropPayload(const std::vector<std::wstring>& paths);

// Build the in-memory CF_DIBV5 payload (BITMAPV5HEADER + 32bpp BGRA
// pixel rows, top-down) for an image. Pure: no GlobalAlloc / no
// SetClipboardData / no WIC.
//
// Layout matches what Office, Paint, and modern shell viewers expect:
// BI_BITFIELDS compression, R/G/B/A masks in BGRA byte order, sRGB
// color space, LCS_GM_GRAPHICS rendering intent, biHeight = -height
// to flag the rows as top-down.
//
// Returns an empty vector when any of the following hold (the caller
// treats empty as failure):
//   * width <= 0 or height <= 0
//   * width or height exceeds kMaxImageDimension
//   * bgra_pixels is null when pixel_bytes_len > 0
//   * pixel_bytes_len does not match width * 4 * height
std::vector<std::uint8_t> BuildCfDibV5Payload(int width, int height,
                                              const std::uint8_t* bgra_pixels,
                                              std::size_t pixel_bytes_len);

// The same layouts written into memory the caller owns, for images that are
// decoded straight into their HGLOBAL. Dimensions must already be validated.
// FillDib writes the header and the flipped rows: `dst` holds
// sizeof(BITMAPINFOHEADER) + width * 4 * height bytes.
void FillDibV5Header(BITMAPV5HEADER& hdr, int width, int height);
void FillDib(std::uint8_t* dst, int width, int height, const std::uint8_t* bgra_pixels);

// Build the in-memory CF_DIB payload: BITMAPINFOHEADER (40 bytes) followed
// by 32bpp BGRA pixel rows stored BOTTOM-UP. Pure: no GlobalAlloc / no
// SetClipboardData / no WIC.
//
// Input pixels are 32bpp BGRA, TOP-DOWN, stride width * 4, no padding —
// the same buffer BuildCfDibV5Payload takes. Unlike the V5 payload there
// are no colour masks and no colour table: the header is a plain
// BI_RGB / 32bpp BITMAPINFOHEADER with a POSITIVE biHeight (bottom-up),
// which is what consumers like Chromium expect from CF_DIB.
//
// Validation is identical to BuildCfDibV5Payload; returns an empty vector
// when any of the following hold (the caller treats empty as failure):
//   * width <= 0 or height <= 0
//   * width or height exceeds kMaxImageDimension
//   * bgra_pixels is null when pixel_bytes_len > 0
//   * pixel_bytes_len does not match width * 4 * height
//
// On success the returned buffer is exactly
// sizeof(BITMAPINFOHEADER) + width * 4 * height bytes.
std::vector<std::uint8_t> BuildCfDibPayload(int width, int height,
                                            const std::uint8_t* bgra_pixels,
                                            std::size_t pixel_bytes_len);

// True when `data` starts with the 8-byte PNG signature
// (0x89 'P' 'N' 'G' 0x0D 0x0A 0x1A 0x0A). False for a null buffer or
// a length shorter than the signature.
bool HasPngSignature(const std::uint8_t* data, std::size_t len);

// Upper bound on the number of FILEDESCRIPTORW entries we'll pack into
// a CFSTR_FILEDESCRIPTORW announcement. ~100k * 592 bytes = ~60 MiB,
// enough headroom for any realistic copy and a clear ceiling against
// upstream-side malformation.
constexpr std::size_t kMaxVirtualFileSpecs = 100'000;

// Build the in-memory CFSTR_FILEDESCRIPTORW payload (FILEGROUPDESCRIPTORW
// header + N FILEDESCRIPTORW slots) from `specs`. Pure: no GlobalAlloc /
// no IDataObject. Layout details:
//   * cItems = specs.size()
//   * each fgd[i].dwFlags = FD_FILESIZE | FD_ATTRIBUTES | FD_PROGRESSUI
//   * dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY for dirs, NORMAL for files
//   * nFileSize{Low,High} split from the 64-bit spec.size
//   * cFileName carries spec.name truncated to MAX_PATH-1 wchars, with
//     surrogate-pair-aware truncation and forward-slash → backslash
//     normalization (legacy shell consumers only honor '\\').
//
// Returns an empty vector when `specs` is empty or when its size exceeds
// kMaxVirtualFileSpecs.
std::vector<std::uint8_t> BuildFileGroupDescriptorPayload(
    const std::vector<VirtualFileSpec>& specs);

// ─── Delayed rendering (Phase 3c) ────────────────────────────────────────
//
// AnnounceDelayedFormatsForType opens the clipboard, empties it, and
// advertises the relevant Win32 format(s) for the requested content type
// with `SetClipboardData(format, NULL)`. The OS records us as the owner;
// when another app calls GetClipboardData on the advertised format, our
// window's WndProc receives WM_RENDERFORMAT and is expected to materialize
// the bytes by calling SetClipboardData(format, hglobal) WITHOUT opening
// the clipboard (the OS already has it open).
//
// For Text: announces CF_UNICODETEXT.
// For Image: announces "PNG", CF_DIBV5 and CF_DIB (each is announced so
//            apps that only ask for one of them work too — the
//            WM_RENDERFORMAT handler materializes a distinct payload
//            layout for each).
bool AnnounceDelayedFormatsForType(HWND owner, proto::ClipboardContentType type);

// RenderTextDuringWmRenderFormat writes CF_UNICODETEXT to the clipboard
// WITHOUT opening it. Call ONLY from inside a WM_RENDERFORMAT handler.
bool RenderTextDuringWmRenderFormat(const std::wstring& text);

// RenderImageDuringWmRenderFormat writes the requested image format to
// the clipboard WITHOUT opening it. Call ONLY from inside a
// WM_RENDERFORMAT handler. `format` is the Win32 clipboard format code
// that the OS asked us to render and may be CF_DIB, CF_DIBV5 or the
// registered "PNG" format (GetCfPng()); each gets its own payload layout
// (standard BITMAPINFOHEADER DIB, BITMAPV5HEADER DIB, original PNG bytes
// respectively).
bool RenderImageDuringWmRenderFormat(UINT format, const std::uint8_t* png, std::size_t png_len);

// Registered clipboard format "PNG" (RegisterClipboardFormatW(L"PNG")).
// Returns 0 if registration failed.
UINT GetCfPng();

// ─── Virtual files via CFSTR_FILEDESCRIPTORW (Phase 4c) ──────────────────
//
// One-time registration of the CFSTR_FILEDESCRIPTORW / CFSTR_FILECONTENTS
// clipboard format atoms. The atoms are process-wide, so we cache them
// after the first lookup. Safe to call multiple times from the STA thread.
UINT GetCfFileDescriptor();
UINT GetCfFileContents();

// "ExcludeClipboardContentFromMonitorProcessing" — registered system-wide
// format that, when advertised by an IDataObject, asks Windows Clipboard
// History (Win+V) and other clipboard monitors to skip snapshotting.
// Required for virtual-file delayed-render IDataObjects so the monitor's
// immediate post-publish probe doesn't replace the live IDataObject with
// a frozen descriptor-only snapshot the user's later Ctrl+V resolves
// against (and silently fails because the snapshot has no IStream
// wiring).
UINT GetCfExcludeFromMonitorProcessing();

// CFSTR_PREFERREDDROPEFFECT — registered system-wide format.  When an
// IDataObject advertises this and returns DROPEFFECT_COPY as the value,
// the shell paste target (Explorer, file dialogs, drag-drop sites) knows
// the source intends a copy operation rather than a move/link.  Without
// it, virtual-file IDataObjects can hit edge cases where the target either
// silently bails the paste, or attempts a move that fails because our
// SetData(CFSTR_PERFORMEDDROPEFFECT) is E_NOTIMPL.  Data is a single
// DWORD = DROPEFFECT_COPY (1).
UINT GetCfPreferredDropEffect();

// "File Attributes Array" — registered clipboard format.  Payload is a
// FILE_ATTRIBUTES_ARRAY (cItems + OR-aggregate + AND-aggregate + per-item
// DWORD attributes) so shell consumers can answer "file vs dir / hidden /
// readonly" without disk hits.  See Raymond Chen,
// https://devblogs.microsoft.com/oldnewthing/20140609-00/?p=783.
UINT GetCfFileAttributesArray();

// Read virtual files (drag-from-Outlook, zip preview, etc.) off the
// current clipboard via OleGetClipboard + GetData(CFSTR_FILEDESCRIPTORW).
// On success, out.virtual_files is populated with per-file metadata and
// out.virtual_data_object holds an AddRef'd IDataObject pointer the caller
// must Release when finished. Returns false when the clipboard doesn't
// advertise CFSTR_FILEDESCRIPTORW or the parse fails.
//
// Must be called on the STA worker thread (uses OleGetClipboard).
bool ReadVirtualFiles(ClipboardSnapshot& out);

// Read one chunk of a virtual file via IDataObject::GetData(
// CFSTR_FILECONTENTS, lindex). `data_object` is the pointer the snapshot
// returned; `lindex` matches VirtualFileEntry::lindex. On success out_data
// is resized to the chunk length actually read and out_is_last reflects
// EOF.
//
// Must be called on the STA worker thread.
bool ReadVirtualFileChunk(void* data_object, std::uint32_t lindex,
                          std::uint64_t offset, std::uint32_t size,
                          std::vector<std::uint8_t>& out_data,
                          bool& out_is_last);

// Release an IDataObject pointer previously held in
// ClipboardSnapshot::virtual_data_object. Wrapper so callers don't have
// to include <unknwn.h> just to call Release().
void ReleaseDataObject(void* data_object);

// AddRef an IDataObject pointer. Used by the dispatcher to pin a virtual
// data object snapshot for the duration of a cross-thread RunSync call so
// the STA worker can't release it out from under us.
void AddRefDataObject(void* data_object);

// ─── WM_RENDERFORMAT re-entrancy guard ───────────────────────────────────
//
// While the STA worker is dispatching WM_RENDERFORMAT or WM_RENDERALLFORMATS,
// the OS already holds the clipboard open on behalf of the paste-target app.
// Any nested OpenClipboard / OleGetClipboard call from a RunSync'd work item
// (SET_CLIPBOARD, GET_CLIPBOARD, ANNOUNCE_DELAYED) would either burn ~150 ms
// in OpenClipboard retries OR — worse — succeed and corrupt the in-flight
// delayed-render handoff.
//
// The STA worker wraps its cb() invocation in OsClipboardHeldGuard so any
// clipboard helper called from the same thread fails fast instead of retrying.
// This lets the pipe thread's RunSync return promptly with an error rather
// than wedging for up to kRenderTimeoutMs.

class OsClipboardHeldGuard {
public:
    OsClipboardHeldGuard();
    ~OsClipboardHeldGuard();
    OsClipboardHeldGuard(const OsClipboardHeldGuard&) = delete;
    OsClipboardHeldGuard& operator=(const OsClipboardHeldGuard&) = delete;
};

// Returns true iff the current thread is inside an OsClipboardHeldGuard
// scope (i.e. inside a WM_RENDERFORMAT / WM_RENDERALLFORMATS dispatch).
bool IsOsClipboardHeldByThisThread();

// Convert UTF-8 → UTF-16 with MultiByteToWideChar. Lossy on invalid input.
std::wstring Utf8ToWide(const std::string& s);
std::string  WideToUtf8(const std::wstring& w);

}  // namespace leviathan::clipboard_helper
