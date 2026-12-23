#pragma once
//
// DispatcherChunkProvider — the FILE_CHUNK_REQUEST / FILE_CHUNK_DATA
// round-trip behind every virtual-file paste.
//
// Pulled out of dispatch.cpp so the wait / correlation / cancellation
// rules can be unit-tested without a PipeServer, an OLE clipboard or the
// Dispatcher itself. The only two things the provider needs from the
// outside are "send this frame to the parent" (a callable, so tests can
// capture the request) and the per-chunk timeout (a constructor argument,
// so tests do not have to wait 30 s to observe a timeout).
//
// Threading:
//   * FetchChunk() runs on the STA worker thread (COM marshals the
//     IStream::Read call there). It sends a FILE_CHUNK_REQUEST and waits
//     for the parent's FILE_CHUNK_DATA reply via MsgWaitForMultipleObjects,
//     which keeps the STA pumping window messages so nested COM marshaling
//     can land.
//   * DeliverChunk() runs on the pipe-accept thread when the parent's
//     FILE_CHUNK_DATA arrives. It finds the matching request by the
//     (transfer_id, file_id, offset) tuple, stages the bytes, and SetEvent's
//     everyone waiting for it.
//   * CancelAll() runs on whichever thread rotates clipboard ownership or
//     shuts the helper down. It wakes every in-flight waiter with
//     STG_E_REVERTED and installs no process-wide gate — later FetchChunk
//     calls (for a fresh ANNOUNCE_DELAYED) are served as normal. It also
//     advances CancelEpoch(), which is how a stream that was between two
//     requests at that moment learns that it is stale.
//
// Concurrency model:
//   The STA's inner message pump inside FetchChunk WILL re-enter
//   IStream::Read for sibling streams (e.g. Explorer copying multiple
//   files in parallel — COM marshals the Read calls into the same STA,
//   and our pump dispatches them). The provider therefore must support
//   multiple in-flight requests at once. Each request gets its own auto-
//   reset event and its own PendingChunk struct; the map keyed by
//   (transfer_id, file_id, offset) is the only shared state.
//
// One frame per tuple:
//   The parent answers a request whose tuple is already in flight with a
//   "duplicate" error. So a tuple is sent once, and a request stays
//   registered after its waiters gave up (a stream released half-way leaves
//   its read-ahead behind) until the reply lands or the timeout has passed.
//   Later requests for the tuple join the one on the wire if their ticket
//   allows it; the others wait until it is gone and then send their own.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "virtual_file_provider.h"

namespace leviathan::clipboard_helper {

// Per-chunk timeout for the FILE_CHUNK_REQUEST round-trip a
// VirtualFileStream::Read does on the STA thread. Tighter than the legacy
// 120 s render budget because Explorer's copy dialog already shows progress
// — long stalls now surface as visible "slow" instead of a frozen shell.
// Caps at 30 s so a single WebRTC packet loss event doesn't pin the STA.
constexpr DWORD kDefaultChunkTimeoutMs = 30 * 1000;

class DispatcherChunkProvider final : public ChunkProvider {
public:
    // Sends one encoded HelperMessage frame to the parent. Returns false
    // when the transport is gone. In production this wraps
    // PipeServer::SendFrame.
    using SendFrameFn = std::function<bool(const std::vector<std::uint8_t>&)>;

    // An empty `send_frame` means "no transport": every FetchChunk fails
    // with E_FAIL before staging anything.
    explicit DispatcherChunkProvider(SendFrameFn send_frame,
                                     DWORD       timeout_ms = kDefaultChunkTimeoutMs);
    ~DispatcherChunkProvider() override;

    DispatcherChunkProvider(const DispatcherChunkProvider&)            = delete;
    DispatcherChunkProvider& operator=(const DispatcherChunkProvider&) = delete;

    // ChunkProvider. Return values (see virtual_file_provider.h):
    //   S_OK            — reply received without error; bytes in out_data
    //   E_INVALIDARG    — empty transfer_id or file_id
    //   E_FAIL          — no transport, send failed, timed out, or the
    //                     parent replied with an error string (LastError())
    //   kSourceChangedHr — that string carries proto::kSourceChangedToken
    //   STG_E_REVERTED  — CancelAll() ran while this request was in flight
    //   E_ABORT         — WM_QUIT arrived while pumping (re-posted so the
    //                     STA's outer loop still sees it)
    HRESULT FetchChunk(const std::string&         transfer_id,
                       const std::string&         file_id,
                       std::uint64_t              offset,
                       std::uint32_t              size,
                       std::vector<std::uint8_t>& out_data,
                       bool&                      out_is_last) override;

    HRESULT FetchFor(ChunkTicket&               ticket,
                     const std::string&         transfer_id,
                     const std::string&         file_id,
                     std::uint64_t              offset,
                     std::uint32_t              size,
                     std::vector<std::uint8_t>& out_data,
                     bool&                      out_is_last) override;
    std::unique_ptr<ChunkRequest> StartFor(const ChunkTicket& ticket,
                                           const std::string& transfer_id,
                                           const std::string& file_id,
                                           std::uint64_t      offset,
                                           std::uint32_t      size) override;
    std::uint64_t Sequence() const override;

    // Sends the request and returns at once. Wait() then behaves like
    // FetchChunk; its timeout counts from the call to Wait().
    std::unique_ptr<ChunkRequest> StartChunk(const std::string& transfer_id,
                                             const std::string& file_id,
                                             std::uint64_t      offset,
                                             std::uint32_t      size) override;

    HRESULT       Pause(DWORD ms, std::uint64_t epoch) override;
    std::uint64_t CancelEpoch() const override;
    std::string   LastError() const override;

    // Pipe thread → STA thread bridge. Completes the request for the
    // (transfer_id, file_id, offset) tuple: hands the bytes (or the
    // parent's error string) to every waiter and signals them, all under
    // the lock. A tuple with no request (timed out / unknown) is dropped
    // quietly. PendingCount() drops when the reply lands, not when the
    // waiter wakes.
    void DeliverChunk(const std::string&         transfer_id,
                      const std::string&         file_id,
                      std::uint64_t              offset,
                      std::vector<std::uint8_t>  data,
                      bool                       is_last,
                      const std::string&         error);

    // Wake every IN-FLIGHT FetchChunk so the helper's shutdown /
    // clipboard-ownership-rotation path doesn't hang the STA. Each
    // existing slot is flagged cancelled and its event is set so the
    // FetchChunk wait wakes, sees slot->cancelled, and returns
    // STG_E_REVERTED. Pauses end the same way. Requests issued after this
    // call are unaffected; streams check CancelEpoch() before issuing one.
    void CancelAll();

    // The connection the requests went out on is gone: every one of them
    // fails with E_FAIL and `reason` now instead of after the timeout, and
    // the tuples may be sent again. Streams are not stale; they retry.
    void FailAll(const std::string& reason);

    // Number of FetchChunk calls whose reply has not landed yet (a
    // delivered request no longer counts even if its waiter has not woken).
    // Exposed for tests and diagnostics.
    std::size_t PendingCount() const;

    DWORD timeout_ms() const { return timeout_ms_; }

private:
    struct PendingChunk {
        HANDLE                       event{nullptr};
        std::vector<std::uint8_t>    data;
        bool                         is_last{false};
        std::string                  error;
        bool                         received{false};
        // Set by CancelAll on existing slots when clipboard ownership
        // rotates or the helper shuts down. Per-slot rather than process-
        // wide so the FetchChunk path can stay open for fresh
        // announcements after a rotation.
        bool                         cancelled{false};
    };

    // A frame on the wire. `waiters` is empty once everyone gave up.
    struct InFlight {
        ULONGLONG                                  sent_at{0};
        std::uint64_t                              sequence{0};
        std::uint64_t                              paste{0};
        std::vector<std::shared_ptr<PendingChunk>> waiters;
        // Want the tuple but not this reply; woken when it is gone.
        std::vector<std::shared_ptr<PendingChunk>> blocked;
    };
    enum class Woken { Signalled, TimedOut, Quit, Failed };

    class PendingRequest;

    // Stages a slot and sends its frame, or joins the request already in
    // flight for the same tuple; the reply may then be shorter or longer
    // than `size`. On failure nothing stays pending. S_FALSE when the tuple
    // is taken: with `block_ms` the slot is then registered as blocked for at
    // most that long, without it there is no slot.
    HRESULT Begin(const ChunkTicket& ticket, const std::string& transfer_id, const std::string& file_id,
                  std::uint64_t offset, std::uint32_t size,
                  std::string& out_key, std::shared_ptr<PendingChunk>& out_slot,
                  DWORD* block_ms);
    // Pumps messages until the slot is completed or cancelled.
    Woken Await(const PendingChunk& slot, DWORD timeout_ms);
    // Pumps messages until the slot completes, then detaches it.
    HRESULT Finish(const std::string& key, const std::shared_ptr<PendingChunk>& slot,
                   std::vector<std::uint8_t>& out_data, bool& out_is_last);
    // Detaches a slot nobody will wait for. Its request stays in flight.
    void Abandon(const std::string& key, const std::shared_ptr<PendingChunk>& slot);

    // Composite key for the in-flight FetchChunk map. The wire fields the
    // parent echoes back (transfer_id, file_id, offset) uniquely identify
    // a request within the current process — file_id is per-announcement
    // and offset prevents collisions when the shell issues sequential
    // Reads on the same stream before the previous one has returned (rare
    // but legal). Format is "<transfer_id>|<file_id>|<decimal-offset>";
    // both transfer_id and file_id are opaque tokens (no embedded '|' is
    // expected, but if one slips through the worst case is a missed
    // correlation that triggers a FetchChunk timeout, not data corruption).
    static std::string MakeKey(const std::string& transfer_id,
                               const std::string& file_id,
                               std::uint64_t      offset);

    // Remove one waiter from its request. Caller MUST hold mu_. The request
    // itself stays registered unless `forget_if_unused` and nobody is left.
    void DetachLocked(const std::string&                   key,
                      const std::shared_ptr<PendingChunk>& slot,
                      bool                                 forget_if_unused);
    // Drop requests without waiters whose reply is no longer expected.
    // Caller MUST hold mu_.
    void PruneLocked(ULONGLONG now);

    SendFrameFn        send_frame_;
    DWORD              timeout_ms_;
    mutable std::mutex mu_;
    // Requests on the wire by tuple. Event HANDLEs are signalled and closed
    // only under mu_.
    std::unordered_map<std::string, InFlight> pending_;
    std::uint64_t       epoch_{0};     // CancelAll calls so far
    std::uint64_t       sequence_{0};  // frames sent so far
    std::vector<HANDLE> pausing_;      // one event per running Pause
    std::string         last_error_;
};

}  // namespace leviathan::clipboard_helper
