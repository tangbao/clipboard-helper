#pragma once
//
// provide_wait — the rules for waiting on PROVIDE_DATA, shared by the three
// backends so they cannot drift apart and can be tested without a display.
//
// `State` is a backend's shared state. Used members: cv, stop, current_hash,
// pending_data, pending_data_hash, requests. Its mutex must be held for every
// call.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace leviathan::clipboard_helper {

// The DATA_REQUESTs sent and what is known about their answers.
//
// The parent answers each request once, but a failure carries only the content
// hash (empty PROVIDE_DATA) or nothing at all (ERROR), and answers can overtake
// each other. So one failure does not say which request it belongs to: it may
// be the late answer for a paste that gave up. Failures are counted, and
// requests fail only once there are as many failures as requests they could
// belong to.
class DataRequests {
public:
    using Clock = std::chrono::steady_clock;

    // Longer than any parent takes to answer. A request this old that nobody
    // waits for was dropped, and must not keep later failures from being
    // recognised.
    static constexpr std::chrono::seconds kAnswerLimit{300};

    // Call before the request goes out. Returns its ticket.
    std::uint64_t Sent(const std::string& hash, Clock::time_point now = Clock::now()) {
        DropLost(now);
        open_.push_back({++last_ticket_, hash, now, true});
        return last_ticket_;
    }

    // Forget requests over the limit. Failures counted so far are then taken to
    // belong to the ones that remain.
    void DropLost(Clock::time_point now) {
        open_.erase(std::remove_if(open_.begin(), open_.end(),
                                   [now](const Request& r) {
                                       return !r.waiting && now >= r.sent_at + kAnswerLimit;
                                   }),
                    open_.end());
        Resolve();
    }
    // When DropLost has something to do next.
    Clock::time_point NextLost() const {
        auto next = Clock::time_point::max();
        for (const auto& r : open_) {
            if (!r.waiting) next = std::min(next, r.sent_at + kAnswerLimit);
        }
        return next;
    }

    // The waiter of `ticket` is gone; its answer may still come.
    void Done(std::uint64_t ticket) {
        for (auto& r : open_) {
            if (r.ticket == ticket) r.waiting = false;
        }
        failed_.erase(std::remove(failed_.begin(), failed_.end(), ticket), failed_.end());
    }

    bool Failed(std::uint64_t ticket) const {
        return std::find(failed_.begin(), failed_.end(), ticket) != failed_.end();
    }

    void AnsweredWithData(const std::string& hash) {
        const auto it = std::find_if(open_.begin(), open_.end(),
                                     [&](const Request& r) { return r.hash == hash; });
        if (it != open_.end()) open_.erase(it);
        Resolve();
    }
    void AnsweredEmpty(const std::string& hash) {
        if (Open(hash) == 0) return;
        empty_.push_back(hash);
        Resolve();
    }
    void AnsweredWithError() {
        if (open_.empty()) return;
        ++errors_;
        Resolve();
    }

private:
    struct Request {
        std::uint64_t     ticket;
        std::string       hash;
        Clock::time_point sent_at;
        bool              waiting;
    };

    std::size_t Open(const std::string& hash) const {
        return static_cast<std::size_t>(std::count_if(
            open_.begin(), open_.end(), [&](const Request& r) { return r.hash == hash; }));
    }
    void Forget(const std::string& hash) {
        empty_.erase(std::remove(empty_.begin(), empty_.end(), hash), empty_.end());
    }
    template <typename Pred>
    void Fail(Pred which) {
        for (const auto& r : open_) {
            if (which(r) && r.waiting) failed_.push_back(r.ticket);
        }
        open_.erase(std::remove_if(open_.begin(), open_.end(), which), open_.end());
    }
    void Resolve() {
        const auto hashes = empty_;
        for (const auto& hash : hashes) {
            const auto failures =
                static_cast<std::size_t>(std::count(empty_.begin(), empty_.end(), hash));
            if (failures == 0 || failures < Open(hash)) continue;
            Fail([&](const Request& r) { return r.hash == hash; });
            Forget(hash);
        }
        if (errors_ + empty_.size() >= open_.size()) {
            Fail([](const Request&) { return true; });
            empty_.clear();
            errors_ = 0;
        }
    }

    std::vector<Request>       open_;    // not answered yet
    std::vector<std::uint64_t> failed_;  // tickets whose waiter has to give up
    std::vector<std::string>   empty_;   // one hash per empty answer not yet assigned
    std::size_t                errors_{0};
    std::uint64_t              last_ticket_{0};
};

// The last content that could not be fetched. A paste asks for several targets
// in turn, and on X11 each would block the main thread for a wait of its own.
class RecentFailure {
public:
    using Clock = std::chrono::steady_clock;

    // Long enough for the targets of one paste, too short to notice when the
    // user tries again.
    static constexpr std::chrono::milliseconds kLifetime{1500};

    void Note(const std::string& hash, Clock::time_point now = Clock::now()) {
        hash_  = hash;
        until_ = now + kLifetime;
    }
    bool Covers(const std::string& hash, Clock::time_point now = Clock::now()) const {
        return hash == hash_ && now < until_;
    }
    void Clear() { until_ = {}; }

private:
    std::string       hash_;
    Clock::time_point until_{};
};

enum class ProvideOutcome {
    Data,      // state.pending_data holds the bytes
    Stopping,  // helper is shutting down or the parent went away
    Stale,     // another announcement replaced this one
    Failed,    // the parent answered that it has nothing
    Timeout,   // the parent did not answer
};

// Record a PROVIDE_DATA. False when it is not for the current announcement and
// was dropped. An empty answer is how the parent reports a failed fetch. It
// must not be stored: the next paste has to ask again instead of getting
// "empty" for as long as the announcement lives. Wake `cv` in every case.
template <typename State>
bool AcceptProvidedData(State& state, const std::string& hash,
                        const std::vector<std::uint8_t>& data) {
    if (data.empty()) {
        state.requests.AnsweredEmpty(hash);
    } else {
        state.requests.AnsweredWithData(hash);
    }
    if (state.current_hash != hash) return false;
    if (!data.empty()) {
        state.pending_data      = data;
        state.pending_data_hash = hash;
    }
    return true;
}

// Wait for the data of `hash`, asked for with the request `ticket`.
template <typename State>
ProvideOutcome WaitForProvidedData(State& state, std::unique_lock<std::mutex>& lock,
                                   const std::string& hash, std::uint64_t ticket,
                                   std::chrono::milliseconds timeout) {
    auto       outcome  = ProvideOutcome::Timeout;
    const auto answered = [&] {
        if (state.stop.load(std::memory_order_acquire)) {
            outcome = ProvideOutcome::Stopping;
        } else if (state.pending_data && state.pending_data_hash == hash) {
            outcome = ProvideOutcome::Data;
        } else if (state.current_hash != hash) {
            outcome = ProvideOutcome::Stale;
        } else if (state.requests.Failed(ticket)) {
            outcome = ProvideOutcome::Failed;
        } else {
            return false;
        }
        return true;
    };
    const auto deadline = DataRequests::Clock::now() + timeout;
    while (!state.cv.wait_until(lock, std::min(deadline, state.requests.NextLost()), answered)) {
        const auto now = DataRequests::Clock::now();
        if (now >= deadline) break;
        state.requests.DropLost(now);  // may settle that ours has failed
    }
    state.requests.Done(ticket);
    return outcome;
}

}  // namespace leviathan::clipboard_helper
