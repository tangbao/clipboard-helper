#include "chunk_provider.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "dispatch_codec.h"
#include "helper_proto.h"
#include "log.h"

namespace leviathan::clipboard_helper {

namespace {

// Dispatches queued messages until none is left or `done()` holds. Checking
// after each one matters: a sibling stream that is read in a tight loop keeps
// the queue filled and would otherwise hold this wait forever. What is left
// needs MWMO_INPUTAVAILABLE to wake the next wait. Returns false on WM_QUIT,
// re-posted for the loops further out.
template <typename Done>
bool PumpQueued(Done done) {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            ::PostQuitMessage(static_cast<int>(msg.wParam));
            return false;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
        if (done()) break;
    }
    return true;
}

}  // namespace

DispatcherChunkProvider::DispatcherChunkProvider(SendFrameFn send_frame, DWORD timeout_ms)
    : send_frame_(std::move(send_frame)), timeout_ms_(timeout_ms) {}

DispatcherChunkProvider::~DispatcherChunkProvider() {
    // Close any leftover events. In practice ReleaseStaBoundResources
    // → CancelAll has already cleaned out the map by the time we get
    // here; this is defensive against torn shutdown paths.
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& [_, request] : pending_) {
        for (auto* slots : {&request.waiters, &request.blocked}) {
            for (auto& slot : *slots) {
                if (slot && slot->event != nullptr) {
                    ::CloseHandle(slot->event);
                    slot->event = nullptr;
                }
            }
        }
    }
    pending_.clear();
}

class DispatcherChunkProvider::PendingRequest final : public ChunkRequest {
public:
    PendingRequest(DispatcherChunkProvider* provider, std::string key,
                   std::shared_ptr<PendingChunk> slot)
        : provider_(provider), key_(std::move(key)), slot_(std::move(slot)) {}
    ~PendingRequest() override {
        if (slot_) provider_->Abandon(key_, slot_);
    }
    // Not sent yet: the tuple is taken by a request this one must not join.
    PendingRequest(DispatcherChunkProvider* provider, const ChunkTicket& ticket,
                   std::string transfer_id, std::string file_id,
                   std::uint64_t offset, std::uint32_t size)
        : provider_(provider), deferred_(true), ticket_(ticket),
          transfer_id_(std::move(transfer_id)), file_id_(std::move(file_id)),
          offset_(offset), size_(size) {}
    PendingRequest(const PendingRequest&)            = delete;
    PendingRequest& operator=(const PendingRequest&) = delete;

    HRESULT Wait(std::vector<std::uint8_t>& out_data, bool& out_is_last) override {
        if (std::exchange(deferred_, false)) {
            return provider_->FetchFor(ticket_, transfer_id_, file_id_, offset_, size_,
                                       out_data, out_is_last);
        }
        const std::shared_ptr<PendingChunk> slot = std::move(slot_);
        slot_ = nullptr;
        if (!slot) return E_UNEXPECTED;
        return provider_->Finish(key_, slot, out_data, out_is_last);
    }
    std::uint64_t WaitedMs() const override { return ticket_.waited_ms; }

private:
    DispatcherChunkProvider*      provider_;
    std::string                   key_;
    std::shared_ptr<PendingChunk> slot_;
    bool                          deferred_{false};
    ChunkTicket                   ticket_;
    std::string                   transfer_id_;
    std::string                   file_id_;
    std::uint64_t                 offset_{0};
    std::uint32_t                 size_{0};
};

HRESULT DispatcherChunkProvider::FetchChunk(const std::string&         transfer_id,
                                            const std::string&         file_id,
                                            std::uint64_t              offset,
                                            std::uint32_t              size,
                                            std::vector<std::uint8_t>& out_data,
                                            bool&                      out_is_last) {
    ChunkTicket nobody;
    return FetchFor(nobody, transfer_id, file_id, offset, size, out_data, out_is_last);
}

HRESULT DispatcherChunkProvider::FetchFor(ChunkTicket&               ticket,
                                          const std::string&         transfer_id,
                                          const std::string&         file_id,
                                          std::uint64_t              offset,
                                          std::uint32_t              size,
                                          std::vector<std::uint8_t>& out_data,
                                          bool&                      out_is_last) {
    out_data.clear();
    out_is_last = false;
    const std::uint64_t epoch = CancelEpoch();
    for (;;) {
        std::string key;
        std::shared_ptr<PendingChunk> slot;
        DWORD block_ms = 0;
        const HRESULT hr = Begin(ticket, transfer_id, file_id, offset, size, key, slot, &block_ms);
        if (FAILED(hr)) return hr;
        if (hr == S_OK) return Finish(key, slot, out_data, out_is_last);

        const std::uint64_t start = NowMs();
        const Woken woken = Await(*slot, block_ms);
        ticket.waited_ms += NowMs() - start;
        std::lock_guard<std::mutex> lock(mu_);
        DetachLocked(key, slot, /*forget_if_unused=*/false);
        ::CloseHandle(slot->event);
        slot->event = nullptr;
        if (woken == Woken::Quit) return E_ABORT;
        if (epoch_ != epoch) return STG_E_REVERTED;
        if (woken == Woken::Failed) return E_FAIL;
    }
}

std::unique_ptr<ChunkRequest> DispatcherChunkProvider::StartChunk(
    const std::string& transfer_id, const std::string& file_id,
    std::uint64_t offset, std::uint32_t size) {
    return StartFor({}, transfer_id, file_id, offset, size);
}

std::unique_ptr<ChunkRequest> DispatcherChunkProvider::StartFor(
    const ChunkTicket& ticket, const std::string& transfer_id, const std::string& file_id,
    std::uint64_t offset, std::uint32_t size) {
    std::string key;
    std::shared_ptr<PendingChunk> slot;
    const HRESULT hr = Begin(ticket, transfer_id, file_id, offset, size, key, slot, nullptr);
    if (FAILED(hr)) return nullptr;
    if (hr == S_FALSE) {
        return std::make_unique<PendingRequest>(this, ticket, transfer_id, file_id, offset, size);
    }
    return std::make_unique<PendingRequest>(this, std::move(key), std::move(slot));
}

std::uint64_t DispatcherChunkProvider::Sequence() const {
    std::lock_guard<std::mutex> lock(mu_);
    return sequence_;
}

void DispatcherChunkProvider::Abandon(const std::string&                   key,
                                      const std::shared_ptr<PendingChunk>& slot) {
    std::lock_guard<std::mutex> lock(mu_);
    DetachLocked(key, slot, /*forget_if_unused=*/false);
    if (slot->event != nullptr) {
        ::CloseHandle(slot->event);
        slot->event = nullptr;
    }
}

HRESULT DispatcherChunkProvider::Begin(const ChunkTicket&             ticket,
                                       const std::string&             transfer_id,
                                       const std::string&             file_id,
                                       std::uint64_t                  offset,
                                       std::uint32_t                  size,
                                       std::string&                   out_key,
                                       std::shared_ptr<PendingChunk>& out_slot,
                                       DWORD*                         block_ms) {
    if (!send_frame_) return E_FAIL;
    if (transfer_id.empty() || file_id.empty()) return E_INVALIDARG;

    // Correlate replies by the (transfer_id, file_id, offset) tuple
    // the parent already echoes back in HelperFileChunkData. transfer_id
    // is the announcement-scoped identifier shen uses to route the
    // request upstream to leviathan; file_id+offset disambiguate
    // requests within an announcement.
    const std::string key = MakeKey(transfer_id, file_id, offset);

    auto slot = std::make_shared<PendingChunk>();
    slot->event = ::CreateEventW(nullptr, /*manualReset=*/FALSE,
                                 /*initial=*/FALSE, nullptr);
    if (slot->event == nullptr) {
        LH_LOG_ERROR("DispatcherChunkProvider: CreateEventW failed");
        return E_FAIL;
    }
    // Register BEFORE sending the frame so the pipe thread can find us as
    // soon as the reply lands. There is no process-wide "canceled" gate:
    // CancelAll flags the waiters that exist when it runs.
    bool send = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const ULONGLONG now = ::GetTickCount64();
        PruneLocked(now);
        auto [it, inserted] = pending_.try_emplace(key);
        // Past the timeout the parent has given up on the old frame too, so
        // a new one is not a duplicate.
        InFlight& request = it->second;
        send = inserted || now - request.sent_at >= timeout_ms_;
        if (send) {
            // Those still waiting for the old frame must not get the reply to
            // this one, which can be of a newer version.
            for (const auto& waiter : request.waiters) {
                waiter->error    = "no reply in time";
                waiter->received = true;
                if (waiter->event) ::SetEvent(waiter->event);
            }
            request.waiters.clear();
            request.sent_at  = now;
            request.sequence = ++sequence_;
            request.paste    = ticket.paste;
        } else if (request.paste != ticket.paste || request.sequence <= ticket.after) {
            if (block_ms == nullptr) {
                ::CloseHandle(slot->event);
                return S_FALSE;
            }
            *block_ms = timeout_ms_ - static_cast<DWORD>(now - request.sent_at);
            request.blocked.push_back(slot);
            out_key  = key;
            out_slot = std::move(slot);
            return S_FALSE;
        }
        request.waiters.push_back(slot);
    }

    if (send) {
        const auto frame = dispatch_codec::EncodeFileChunkRequestOutbound(
            transfer_id, file_id, offset, size);
        if (!send_frame_(frame)) {
            std::lock_guard<std::mutex> lock(mu_);
            DetachLocked(key, slot, /*forget_if_unused=*/true);
            last_error_ = "request could not be sent";
            ::CloseHandle(slot->event);
            slot->event = nullptr;
            return E_FAIL;
        }
    }
    out_key  = key;
    out_slot = std::move(slot);
    return S_OK;
}

DispatcherChunkProvider::Woken DispatcherChunkProvider::Await(const PendingChunk& slot,
                                                              DWORD               timeout_ms) {
    // Wait on this request's specific event. MsgWaitForMultipleObjects
    // with QS_ALLINPUT keeps the STA pumping so sibling IStream::Read
    // calls (for other files in a multi-file paste) and the helper's
    // own WM_CLIPBOARDUPDATE notifications can still dispatch.
    const DWORD start = ::GetTickCount();
    for (;;) {
        const DWORD elapsed = ::GetTickCount() - start;
        if (elapsed >= timeout_ms) return Woken::TimedOut;
        const DWORD wait_result = ::MsgWaitForMultipleObjectsEx(
            1, &slot.event, timeout_ms - elapsed, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait_result == WAIT_OBJECT_0) return Woken::Signalled;
        if (wait_result == WAIT_TIMEOUT) return Woken::TimedOut;
        if (wait_result != WAIT_OBJECT_0 + 1) return Woken::Failed;
        // While a message was handled, our event may have been set by
        // DeliverChunk OR by CancelAll; re-check under the lock.
        const auto completed = [&] {
            std::lock_guard<std::mutex> lock(mu_);
            return slot.cancelled || slot.received;
        };
        if (!PumpQueued(completed)) return Woken::Quit;
        if (completed()) return Woken::Signalled;
    }
}

HRESULT DispatcherChunkProvider::Finish(const std::string&                   key,
                                        const std::shared_ptr<PendingChunk>& slot,
                                        std::vector<std::uint8_t>&           out_data,
                                        bool&                                out_is_last) {
    out_data.clear();
    out_is_last = false;

    const Woken woken    = Await(*slot, timeout_ms_);
    const bool  got_quit = woken == Woken::Quit;
    const bool  gave_up  = woken == Woken::TimedOut;

    // Detach THIS waiter under the lock. A delivered request is already gone
    // from the map, so this is a no-op for it. After a timeout the request is
    // forgotten as well, so that asking again sends a new frame; after a
    // cancellation its reply is still on the way.
    //
    // The event is closed under the same lock DeliverChunk / CancelAll
    // signal it under, so neither can SetEvent a HANDLE we have already
    // closed (and the kernel may have handed to someone else).
    bool received = false;
    bool canceled = false;
    std::vector<std::uint8_t> data;
    bool is_last = false;
    std::string error;
    {
        std::lock_guard<std::mutex> lock(mu_);
        received = slot->received;
        canceled = slot->cancelled;
        data     = std::move(slot->data);
        is_last  = slot->is_last;
        error    = std::move(slot->error);
        if (!received) {
            last_error_ = "no reply in time";
        } else if (!error.empty()) {
            last_error_ = error;
        }
        // Unless someone sent the tuple again meanwhile.
        const auto it = pending_.find(key);
        DetachLocked(key, slot, gave_up && it != pending_.end() &&
                                    ::GetTickCount64() - it->second.sent_at >= timeout_ms_);
        ::CloseHandle(slot->event);
        slot->event = nullptr;
    }

    if (got_quit) {
        return E_ABORT;
    }
    if (canceled && !received) {
        return STG_E_REVERTED;
    }
    if (!received) {
        return E_FAIL;  // timeout
    }
    if (!error.empty()) {
        // The stream logs LastError() once per interruption; a line for every
        // attempt would bury it.
        if (TraceEnabled()) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "[trace] DispatcherChunkProvider: parent error: %.96s", error.c_str());
            LH_LOG_INFO(buf);
        }
        return proto::IsSourceChanged(error) ? kSourceChangedHr : E_FAIL;
    }
    out_data    = std::move(data);
    out_is_last = is_last;
    return S_OK;
}

void DispatcherChunkProvider::DeliverChunk(const std::string&         transfer_id,
                                           const std::string&         file_id,
                                           std::uint64_t              offset,
                                           std::vector<std::uint8_t>  data,
                                           bool                       is_last,
                                           const std::string&         error) {
    const std::string key = MakeKey(transfer_id, file_id, offset);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = pending_.find(key);
    if (it == pending_.end()) return;  // timed out / unknown
    // Take the request out under the lock: one reply completes it, and a
    // second reply for the tuple cannot overwrite bytes not read yet.
    const auto waiters = std::move(it->second.waiters);
    for (const auto& slot : it->second.blocked) {
        slot->received = true;
        if (slot->event) ::SetEvent(slot->event);
    }
    pending_.erase(it);

    for (std::size_t i = 0; i < waiters.size(); ++i) {
        PendingChunk& slot = *waiters[i];
        if (i + 1 < waiters.size()) {
            slot.data = data;
        } else {
            slot.data = std::move(data);
        }
        slot.is_last  = is_last;
        slot.error    = error;
        slot.received = true;
        // Signal while still holding mu_. The waiter closes the event only
        // under the same lock, so the HANDLE cannot be closed (and its value
        // recycled by the kernel for something else) between our check and
        // the SetEvent.
        if (slot.event) ::SetEvent(slot.event);
    }
}

HRESULT DispatcherChunkProvider::Pause(DWORD ms, std::uint64_t epoch) {
    HANDLE wake = ::CreateEventW(nullptr, /*manualReset=*/TRUE, /*initial=*/FALSE, nullptr);
    if (wake == nullptr) return E_FAIL;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (epoch_ != epoch) {
            ::CloseHandle(wake);
            return STG_E_REVERTED;
        }
        pausing_.push_back(wake);
    }
    const ULONGLONG start = ::GetTickCount64();
    const auto over = [&] {
        return ::GetTickCount64() - start >= ms || CancelEpoch() != epoch;
    };
    HRESULT hr = S_OK;
    while (!over()) {
        const DWORD remaining = ms - static_cast<DWORD>(
            std::min<ULONGLONG>(::GetTickCount64() - start, ms));
        const DWORD r = ::MsgWaitForMultipleObjectsEx(1, &wake, remaining, QS_ALLINPUT,
                                                      MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 + 1) {
            if (!PumpQueued(over)) {
                hr = E_ABORT;
                break;
            }
        } else if (r != WAIT_OBJECT_0 && r != WAIT_TIMEOUT) {
            hr = E_FAIL;
            break;
        }
    }
    std::lock_guard<std::mutex> lock(mu_);
    pausing_.erase(std::find(pausing_.begin(), pausing_.end(), wake));
    ::CloseHandle(wake);
    if (hr == S_OK && epoch_ != epoch) hr = STG_E_REVERTED;
    return hr;
}

std::uint64_t DispatcherChunkProvider::CancelEpoch() const {
    std::lock_guard<std::mutex> lock(mu_);
    return epoch_;
}

std::string DispatcherChunkProvider::LastError() const {
    std::lock_guard<std::mutex> lock(mu_);
    return last_error_;
}

void DispatcherChunkProvider::CancelAll() {
    std::lock_guard<std::mutex> lock(mu_);
    ++epoch_;
    for (HANDLE wake : pausing_) ::SetEvent(wake);
    for (auto& [_, request] : pending_) {
        for (auto* slots : {&request.waiters, &request.blocked}) {
            for (auto& slot : *slots) {
                slot->cancelled = true;
                // Signal under the lock for the same reason as in
                // DeliverChunk: the waiter closes its event under mu_.
                if (slot->event) ::SetEvent(slot->event);
            }
        }
    }
}

void DispatcherChunkProvider::FailAll(const std::string& reason) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& [_, request] : pending_) {
        for (auto* slots : {&request.waiters, &request.blocked}) {
            for (auto& slot : *slots) {
                slot->error    = reason;
                slot->received = true;
                if (slot->event) ::SetEvent(slot->event);
            }
        }
    }
    pending_.clear();
}

std::size_t DispatcherChunkProvider::PendingCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t n = 0;
    for (const auto& [_, request] : pending_) {
        n += request.waiters.size();
    }
    return n;
}

std::string DispatcherChunkProvider::MakeKey(const std::string& transfer_id,
                                             const std::string& file_id,
                                             std::uint64_t      offset) {
    std::string key;
    key.reserve(transfer_id.size() + file_id.size() + 24);
    key.append(transfer_id);
    key.push_back('|');
    key.append(file_id);
    key.push_back('|');
    key.append(std::to_string(offset));
    return key;
}

void DispatcherChunkProvider::DetachLocked(const std::string&                   key,
                                           const std::shared_ptr<PendingChunk>& slot,
                                           bool forget_if_unused) {
    auto it = pending_.find(key);
    if (it == pending_.end()) return;
    InFlight& request = it->second;
    for (auto* slots : {&request.waiters, &request.blocked}) {
        slots->erase(std::remove(slots->begin(), slots->end(), slot), slots->end());
    }
    if (forget_if_unused && request.waiters.empty() && request.blocked.empty()) pending_.erase(it);
}

void DispatcherChunkProvider::PruneLocked(ULONGLONG now) {
    for (auto it = pending_.begin(); it != pending_.end();) {
        const InFlight& request = it->second;
        if (request.waiters.empty() && request.blocked.empty() && now - request.sent_at >= timeout_ms_) {
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace leviathan::clipboard_helper
