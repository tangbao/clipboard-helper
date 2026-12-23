#pragma once
//
// virtual_file_provider — IDataObject server for delivering remote-clipboard
// files via OLE virtual files (CFSTR_FILEDESCRIPTORW + CFSTR_FILECONTENTS).
//
// Replaces the CF_HDROP delayed-rendering path for content_type=Files. With
// virtual files the OS pulls bytes lazily via IStream::Read, so the helper
// never blocks the shell waiting for shen to download a remote file — the
// behavior that made Explorer freeze and the desktop go black with the old
// 120 s WM_RENDERFORMAT wait. See plan-virtual-file-clipboard.md.
//
// Lifetime:
//   * CreateVirtualClipboardDataObject returns an IDataObject* with
//     refcount=1. Pass it to OleSetClipboard (which AddRefs) and Release
//     your reference, OR call Release() yourself to dispose.
//   * The IDataObject hands out fresh VirtualFileStream instances for
//     each CFSTR_FILECONTENTS GetData. Consumers Release() them after use.
//   * `provider` is borrowed — the caller must keep it alive at least until
//     the IDataObject AND any outstanding IStream proxies are released.
//
// Threading:
//   * The IDataObject is created on, and intended to live on, the helper's
//     single STA worker thread. COM marshaling routes incoming GetData /
//     IStream::Read calls from external apartments back to the STA thread.
//   * ChunkProvider::FetchChunk MUST therefore be safe to call from the
//     STA thread while it is mid-COM-call; in practice the implementation
//     pumps messages via MsgWaitForMultipleObjects so a nested OLE
//     marshaled call cannot deadlock.
//   * If we later observe re-entrancy problems we will install
//     CoCreateFreeThreadedMarshaler so calls run on the inbound RPC
//     thread instead. Phase 5 risk in the plan.

#include <windows.h>
#include <ole2.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "virtual_file_spec.h"

namespace leviathan::clipboard_helper {

// The peer reports that the file changed while it was being read. Explorer
// shows the system text for it: "... externally altered so that the opened
// file is no longer valid".
constexpr HRESULT kSourceChangedHr = __HRESULT_FROM_WIN32(ERROR_FILE_INVALID);

// How long a stream keeps asking for a chunk that failed. Chunks are addressed
// by offset, so asking again is always safe.
//
// The budget is wall-clock time without a received byte, from the start of the
// first attempt that failed. A request that was not answered for 30 s has thus
// used half of it, and a peer that never answers gets two or three attempts,
// one that refuses at once about thirty. The budget is checked after an
// attempt, so the last one may overrun it by the request timeout.
struct RetryPolicy {
    DWORD first_pause_ms{250};    // doubles after every attempt
    DWORD max_pause_ms{2'000};
    DWORD budget_ms{60'000};
    // Limits for a file of which no byte has arrived, when that is not an
    // interruption: nothing reached the paste as a whole within the last
    // budget_ms, or other files of it do get through. The file is then more
    // likely missing, and the user should hear about it soon.
    int   fresh_retries{2};
    DWORD fresh_budget_ms{3'000};
};

// A chunk request that is already on its way. Destroying it before Wait()
// gives up on the reply.
class ChunkRequest {
public:
    virtual ~ChunkRequest() = default;

    // Blocks until the reply arrives; same results as ChunkProvider::FetchChunk.
    // Call at most once.
    virtual HRESULT Wait(std::vector<std::uint8_t>& out_data, bool& out_is_last) = 0;

    // Part of Wait() spent as ChunkTicket::waited_ms describes.
    virtual std::uint64_t WaitedMs() const { return 0; }
};

// On whose behalf a chunk is requested. A request for a tuple that is already
// on the wire may share that reply only if both belong to one paste and the
// frame was sent after the reader began. Anything else may be left over from
// an earlier version of the file.
struct ChunkTicket {
    std::uint64_t paste{0};
    std::uint64_t after{0};       // ChunkProvider::Sequence() when the reader began
    // Out: time spent until an older request for the tuple was out of the
    // way. It says nothing about the link, so no retry budget pays for it.
    std::uint64_t waited_ms{0};
};

// Abstract callback the IDataObject uses to pull file bytes from upstream
// (in practice the parent process via the dispatcher's PipeServer round-
// trip).
//
// FetchChunk MUST be safe to call from any thread COM marshals into us
// (typically the STA worker thread). Implementations are expected to
// block until the bytes are available, propagate cancellation via
// E_ABORT, and surface ownership-change races as STG_E_REVERTED so the
// shell aborts the in-flight copy cleanly.
class ChunkProvider {
public:
    virtual ~ChunkProvider() = default;

    // Synchronously fetch up to `size` bytes starting at `offset` for the
    // file identified by (`transfer_id`, `file_id`). On success `out_data`
    // is resized to the number of bytes actually read — may be less than
    // `size` at EOF. `out_is_last` reflects EOF as observed by the
    // upstream producer; this is advisory (IStream callers also see
    // short reads via pcbRead).
    //
    // The `transfer_id` is carried alongside `file_id` so concurrent
    // announcements don't have their chunk requests collide on file_id
    // alone (file_id is opaque and only unique within an announcement).
    //
    // Return values:
    //   S_OK            — bytes available in out_data (may be zero at EOF)
    //   E_ABORT         — caller-initiated cancellation
    //   STG_E_REVERTED  — clipboard ownership rotated, stream stale
    //   E_FAIL          — transport / parent error; may be asked again
    //   kSourceChangedHr — the file changed; the transfer is over
    virtual HRESULT FetchChunk(const std::string&         transfer_id,
                               const std::string&         file_id,
                               std::uint64_t              offset,
                               std::uint32_t              size,
                               std::vector<std::uint8_t>& out_data,
                               bool&                      out_is_last) = 0;

    // Send the request without waiting, so a stream can keep several in
    // flight. Returns nullptr when the provider does not support it or the
    // request could not be sent; the caller then uses FetchChunk, which
    // reports why. The provider must outlive the returned request.
    virtual std::unique_ptr<ChunkRequest> StartChunk(const std::string& transfer_id,
                                                     const std::string& file_id,
                                                     std::uint64_t      offset,
                                                     std::uint32_t      size) {
        (void)transfer_id; (void)file_id; (void)offset; (void)size;
        return nullptr;
    }

    // The same on behalf of a stream. When the tuple is on the wire for
    // someone the ticket may not share with, FetchFor first waits until that
    // reply was dropped or can no longer come; a request from StartFor does so
    // in its Wait(). Providers without shared requests need neither.
    virtual HRESULT FetchFor(ChunkTicket&               ticket,
                             const std::string&         transfer_id,
                             const std::string&         file_id,
                             std::uint64_t              offset,
                             std::uint32_t              size,
                             std::vector<std::uint8_t>& out_data,
                             bool&                      out_is_last) {
        (void)ticket;
        return FetchChunk(transfer_id, file_id, offset, size, out_data, out_is_last);
    }
    virtual std::unique_ptr<ChunkRequest> StartFor(const ChunkTicket& ticket,
                                                   const std::string& transfer_id,
                                                   const std::string& file_id,
                                                   std::uint64_t      offset,
                                                   std::uint32_t      size) {
        (void)ticket;
        return StartChunk(transfer_id, file_id, offset, size);
    }
    // Number of the last request sent.
    virtual std::uint64_t Sequence() const { return 0; }

    // Waits between two attempts while pumping messages. S_OK once `ms` have
    // passed, STG_E_REVERTED as soon as CancelEpoch() is no longer `epoch`,
    // E_ABORT on WM_QUIT. Any other result means "do not try again", which is
    // what a provider without retries gets.
    virtual HRESULT Pause(DWORD ms, std::uint64_t epoch) {
        (void)ms; (void)epoch;
        return E_NOTIMPL;
    }

    // Advances whenever everything handed out so far becomes stale. A data
    // object and its streams compare it with the value the data object was
    // created under, so newer ones are unaffected.
    virtual std::uint64_t CancelEpoch() const { return 0; }

    // Clock the retry budget is measured with.
    virtual std::uint64_t NowMs() const { return ::GetTickCount64(); }

    // Text for the most recent E_FAIL, for the log.
    virtual std::string LastError() const { return {}; }
};

// Create an IDataObject server that advertises CFSTR_FILEDESCRIPTORW
// (metadata for `specs`) and CFSTR_FILECONTENTS / TYMED_ISTREAM (one
// VirtualFileStream per file, lazily produced on demand against
// `provider`).
//
// `transfer_id` is the announcement-scoped identifier passed back to
// the ChunkProvider for every FetchChunk; the data object captures it
// at construction so concurrent announcements cannot cross-talk.
//
// `provider` is borrowed; it must outlive the returned IDataObject and
// any outstanding IStream proxies handed out by it.
//
// The returned interface starts with refcount=1. Caller is responsible
// for the initial Release (OleSetClipboard takes its own reference when
// you hand the pointer off).
HRESULT CreateVirtualClipboardDataObject(std::vector<VirtualFileSpec> specs,
                                         std::string                  transfer_id,
                                         ChunkProvider*               provider,
                                         IDataObject**                out_object,
                                         const RetryPolicy&           retry = {});

}  // namespace leviathan::clipboard_helper
