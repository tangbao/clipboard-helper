// virtual_file_resume_test.cpp — what a pasting stream does when a chunk does
// not arrive: how long it asks again, when it gives up, and what ends it.
//
// The provider below has its own clock. A request takes as long as the test
// says and a pause moves the clock, so a minute of retrying costs nothing.
// Everything runs on one thread, and nothing is put on the clipboard.

#include <windows.h>
#include <ole2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "chunk_provider.h"
#include "clipboard_ops.h"
#include "dispatch_codec.h"
#include "virtual_file_provider.h"

using leviathan::clipboard_helper::ChunkProvider;
using leviathan::clipboard_helper::ChunkRequest;
using leviathan::clipboard_helper::ChunkTicket;
using leviathan::clipboard_helper::CreateVirtualClipboardDataObject;
using leviathan::clipboard_helper::DispatcherChunkProvider;
using leviathan::clipboard_helper::GetCfFileContents;
using leviathan::clipboard_helper::kSourceChangedHr;
using leviathan::clipboard_helper::RetryPolicy;
using leviathan::clipboard_helper::VirtualFileSpec;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t KiB = 1024;
constexpr std::uint32_t MiB = 1024 * KiB;
constexpr std::uint32_t kReadSize = 64 * KiB;

// The documented policy, spelled out so that a changed default shows.
constexpr std::uint64_t kBudgetMs      = 60'000;
constexpr std::uint64_t kFreshBudgetMs = 3'000;
constexpr std::size_t   kFreshAttempts = 1 + 2;   // the first and fresh_retries

std::uint8_t ByteAt(std::size_t file, std::uint64_t offset) {
    std::uint64_t word = (offset / 8 + 1) * 0x9E3779B97F4A7C15ull + file * 0xC2B2AE3D27D4EB4Full;
    word ^= word >> 29;
    return static_cast<std::uint8_t>(word >> (8 * (offset % 8)));
}

Bytes Source(std::size_t file, std::uint64_t offset, std::size_t len) {
    Bytes b(len);
    for (std::size_t i = 0; i < len; ++i) b[i] = ByteAt(file, offset + i);
    return b;
}

struct Call {
    std::size_t   file{0};
    std::uint64_t offset{0};
    std::uint32_t size{0};
    bool          started{false};
    std::uint64_t at_ms{0};       // the clock when it was sent
    std::size_t   version{0};     // of the file at that time
};

struct Reply {
    HRESULT       hr{S_OK};
    std::uint64_t took_ms{0};
    std::uint32_t bytes{UINT32_MAX};  // clipped to the request
    std::uint64_t in_line_ms{0};      // before that, spent waiting for its turn
};

Reply Fail(std::uint64_t took_ms = 0) { return {E_FAIL, took_ms}; }

class FakePeer : public ChunkProvider {
public:
    std::function<Reply(const Call&)> on_request;    // default: answers in full
    std::function<void()>             during_pause;  // before the clock moves
    bool    can_start{false};
    bool    can_pause{true};
    HRESULT pause_hr{S_OK};

    std::uint64_t              now{1'000'000};
    std::uint64_t              epoch{0};
    std::size_t                version{0};   // contents served from now on
    std::vector<Call>          calls;
    std::vector<std::uint64_t> pauses;

    void ForgetCalls() { calls.clear(); pauses.clear(); }
    std::vector<Call> CallsTo(std::size_t file) const {
        std::vector<Call> r;
        for (const Call& c : calls) if (c.file == file) r.push_back(c);
        return r;
    }
    // Requests for a single byte; the tests never read that little themselves.
    std::vector<Call> Probes() const {
        std::vector<Call> r;
        for (const Call& c : calls) if (c.size == 1) r.push_back(c);
        return r;
    }
    std::uint64_t PausedMs() const {
        std::uint64_t n = 0;
        for (const std::uint64_t p : pauses) n += p;
        return n;
    }

    HRESULT FetchChunk(const std::string& transfer_id, const std::string& file_id,
                       std::uint64_t offset, std::uint32_t size, Bytes& out,
                       bool& out_is_last) override {
        return Answer(Record(transfer_id, file_id, offset, size, false), out, out_is_last);
    }
    HRESULT FetchFor(ChunkTicket& ticket, const std::string& transfer_id, const std::string& file_id,
                     std::uint64_t offset, std::uint32_t size, Bytes& out, bool& out_is_last) override {
        const HRESULT hr = FetchChunk(transfer_id, file_id, offset, size, out, out_is_last);
        ticket.waited_ms += in_line_ms_;
        return hr;
    }
    std::unique_ptr<ChunkRequest> StartChunk(const std::string& transfer_id,
                                             const std::string& file_id, std::uint64_t offset,
                                             std::uint32_t size) override {
        if (!can_start) return nullptr;
        return std::make_unique<Request>(this, Record(transfer_id, file_id, offset, size, true));
    }
    HRESULT Pause(DWORD ms, std::uint64_t for_epoch) override {
        if (!can_pause) return E_NOTIMPL;
        // Bounds a stream that would never give up.
        if (pauses.size() > 2000) return E_ABORT;
        pauses.push_back(ms);
        if (during_pause) during_pause();
        if (epoch != for_epoch) return STG_E_REVERTED;
        if (pause_hr != S_OK) return pause_hr;
        now += ms;
        return S_OK;
    }
    std::uint64_t CancelEpoch() const override { return epoch; }
    std::uint64_t NowMs() const override { return now; }

private:
    class Request final : public ChunkRequest {
    public:
        Request(FakePeer* peer, const Call& call) : peer_(peer), call_(call) {}
        HRESULT Wait(Bytes& out, bool& out_is_last) override {
            const HRESULT hr = peer_->Answer(call_, out, out_is_last);
            waited_ms_ = peer_->in_line_ms_;
            return hr;
        }
        std::uint64_t WaitedMs() const override { return waited_ms_; }
    private:
        FakePeer*     peer_;
        Call          call_;
        std::uint64_t waited_ms_{0};
    };

    Call Record(const std::string& transfer_id, const std::string& file_id,
                std::uint64_t offset, std::uint32_t size, bool started) {
        EXPECT_EQ(transfer_id, "tx");
        const Call call{static_cast<std::size_t>(std::stoul(file_id)), offset, size, started, now, version};
        calls.push_back(call);
        return call;
    }
    HRESULT Answer(const Call& call, Bytes& out, bool& out_is_last) {
        out.clear();
        out_is_last = false;
        const Reply reply = on_request ? on_request(call) : Reply{};
        in_line_ms_ = reply.in_line_ms;
        now += reply.took_ms + reply.in_line_ms;
        if (FAILED(reply.hr)) return reply.hr;
        out = Source(call.file + 100 * call.version, call.offset, std::min(reply.bytes, call.size));
        return S_OK;
    }

    std::uint64_t in_line_ms_{0};   // of the last answer
};

// `file` as it is in `version`.
Bytes Version(std::size_t version, std::uint64_t offset, std::size_t len, std::size_t file = 0) {
    return Source(file + 100 * version, offset, len);
}

class Stream {
public:
    explicit Stream(IStream* stream = nullptr) : stream_(stream) {}
    ~Stream() { if (stream_ != nullptr) stream_->Release(); }
    Stream(Stream&& other) noexcept : stream_(std::exchange(other.stream_, nullptr)) {}
    Stream(const Stream&)            = delete;
    Stream& operator=(const Stream&) = delete;
    Stream& operator=(Stream&& other) noexcept {
        if (this != &other) {
            if (stream_ != nullptr) stream_->Release();
            stream_ = std::exchange(other.stream_, nullptr);
        }
        return *this;
    }

    explicit operator bool() const { return stream_ != nullptr; }
    IStream* operator->() const { return stream_; }
    Stream Clone() const {
        IStream* clone = nullptr;
        EXPECT_EQ(stream_->Clone(&clone), S_OK);
        return Stream(clone);
    }

private:
    IStream* stream_;
};

// One paste: a data object with a file per entry of `sizes`.
class Paste {
public:
    Paste(ChunkProvider& provider, const std::vector<std::uint64_t>& sizes,
          const RetryPolicy& retry = {}) {
        std::vector<VirtualFileSpec> specs;
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            VirtualFileSpec spec;
            spec.name    = L"file" + std::to_wstring(i);
            spec.size    = sizes[i];
            spec.file_id = std::to_string(i);
            specs.push_back(std::move(spec));
        }
        EXPECT_EQ(CreateVirtualClipboardDataObject(specs, "tx", &provider, &object_, retry), S_OK);
    }
    ~Paste() { if (object_ != nullptr) object_->Release(); }
    Paste(const Paste&)            = delete;
    Paste& operator=(const Paste&) = delete;

    HRESULT TryOpen(std::size_t file, Stream& out) const {
        FORMATETC fe{static_cast<CLIPFORMAT>(GetCfFileContents()), nullptr, DVASPECT_CONTENT,
                     static_cast<LONG>(file), TYMED_ISTREAM};
        STGMEDIUM medium{};
        const HRESULT hr = object_->GetData(&fe, &medium);
        out = Stream(SUCCEEDED(hr) ? medium.pstm : nullptr);
        return hr;
    }
    Stream Open(std::size_t file) const {
        Stream s;
        EXPECT_EQ(TryOpen(file, s), S_OK);
        return s;
    }

private:
    IDataObject* object_{nullptr};
};

HRESULT Read(const Stream& s, Bytes& out, ULONG size = kReadSize) {
    out.clear();
    if (!s) return E_POINTER;   // opening it failed, and was reported then
    out.assign(size, 0xEE);
    ULONG got = 0;
    const HRESULT hr = s->Read(out.data(), size, &got);
    if (FAILED(hr)) EXPECT_EQ(got, 0u) << "a failed read reported bytes";
    out.resize(got);
    return hr;
}

HRESULT ReadHr(const Stream& s) {
    Bytes ignored;
    return Read(s, ignored);
}

void SeekTo(const Stream& s, std::uint64_t offset) {
    LARGE_INTEGER to{};
    to.QuadPart = static_cast<LONGLONG>(offset);
    ASSERT_EQ(s->Seek(to, STREAM_SEEK_SET, nullptr), S_OK);
}

// Reads on from `out.size()` until the end or the first failure.
HRESULT ReadRest(const Stream& s, Bytes& out, ULONG size = kReadSize) {
    for (;;) {
        Bytes part;
        const HRESULT hr = Read(s, part, size);
        if (FAILED(hr)) return hr;
        out.insert(out.end(), part.begin(), part.end());
        if (hr == S_FALSE) return S_OK;
        if (part.empty()) return E_UNEXPECTED;
    }
}

constexpr std::uint64_t kFile = 8 * kReadSize;

}  // namespace

// ─── A stream that has received something ─────────────────────────────────

TEST(Resume, AsksForTheSameOffsetWithGrowingPausesUntilTheBudgetIsUsed) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    const std::uint64_t start = peer.now;
    peer.on_request = [](const Call&) { return Fail(); };

    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.now - start, kBudgetMs);
    ASSERT_GE(peer.pauses.size(), 4u);
    EXPECT_EQ(peer.pauses[0], 250u);
    EXPECT_EQ(peer.pauses[1], 500u);
    EXPECT_EQ(peer.pauses[2], 1000u);
    EXPECT_EQ(peer.pauses[3], 2000u);
    // The last one is cut to what is left of the budget.
    for (std::size_t i = 4; i + 1 < peer.pauses.size(); ++i) EXPECT_EQ(peer.pauses[i], 2000u);
    EXPECT_LE(peer.pauses.back(), 2000u);
    EXPECT_EQ(peer.calls.size(), peer.pauses.size() + 1);
    for (const Call& c : peer.calls) {
        EXPECT_EQ(c.offset, kReadSize);
        EXPECT_EQ(c.size, kReadSize);
    }
}

TEST(Resume, TheBudgetCountsFromTheStartOfTheFailedAttempt) {
    // A peer that never answers: every attempt runs into the 30 s timeout.
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    const std::uint64_t start = peer.now;
    peer.on_request = [](const Call&) { return Fail(30'000); };

    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.calls.size(), 2u);
    EXPECT_EQ(peer.now - start, 60'250u);
}

TEST(Resume, ContinuesWhereItStoppedWhenThePeerComesBackInTime) {
    for (const std::uint64_t outage : {1ull, 10'000ull, 59'000ull}) {
        SCOPED_TRACE(outage);
        FakePeer peer;
        Paste    paste(peer, {kFile});
        Stream   s = paste.Open(0);
        Bytes    got;
        ASSERT_EQ(Read(s, got), S_OK);
        const std::uint64_t back = peer.now + outage;
        peer.on_request = [&](const Call& c) { return c.at_ms < back ? Fail() : Reply{}; };
        EXPECT_EQ(ReadRest(s, got), S_OK);
        EXPECT_TRUE(got == Source(0, 0, kFile));
    }
}

TEST(Resume, EveryReceivedChunkRestoresTheWholeBudgetAndTheShortPause) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    Bytes    got;
    ASSERT_EQ(Read(s, got), S_OK);
    // 50 s without a byte before each chunk, 350 s in all.
    std::uint64_t back   = peer.now + 50'000;
    std::uint64_t offset = kReadSize;
    peer.on_request = [&](const Call& c) {
        if (c.offset != offset) {
            offset = c.offset;
            back   = c.at_ms + 50'000;
        }
        return c.at_ms < back ? Fail() : Reply{};
    };
    ASSERT_EQ(ReadRest(s, got), S_OK);
    EXPECT_TRUE(got == Source(0, 0, kFile));
    EXPECT_EQ(std::count(peer.pauses.begin(), peer.pauses.end(), 250u), 7);
}

TEST(Resume, AFailedReadMovesNothing) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    Bytes    got;
    ASSERT_EQ(Read(s, got), S_OK);
    peer.on_request = [](const Call&) { return Fail(); };
    ASSERT_EQ(ReadHr(s), E_FAIL);
    peer.on_request = nullptr;
    EXPECT_EQ(ReadRest(s, got), S_OK);
    EXPECT_TRUE(got == Source(0, 0, kFile));
}

TEST(Resume, AnEmptyReplyInTheMiddleOfAFileIsAskedForAgain) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    Bytes    got;
    ASSERT_EQ(Read(s, got), S_OK);
    int empty = 3;
    peer.on_request = [&](const Call&) { return empty-- > 0 ? Reply{S_OK, 0, 0} : Reply{}; };
    EXPECT_EQ(ReadRest(s, got), S_OK);
    EXPECT_TRUE(got == Source(0, 0, kFile));
    EXPECT_EQ(peer.pauses.size(), 3u);
}

TEST(Resume, ACustomPolicyIsFollowed) {
    RetryPolicy retry;
    retry.first_pause_ms = 10;
    retry.max_pause_ms   = 40;
    retry.budget_ms      = 100;
    FakePeer peer;
    Paste    paste(peer, {kFile}, retry);
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.on_request = [](const Call&) { return Fail(); };
    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.pauses, (std::vector<std::uint64_t>{10, 20, 40, 30}));
}

TEST(Resume, WithoutPauseAFailureIsReportedAtOnce) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    peer.can_pause  = false;
    peer.on_request = [](const Call&) { return Fail(); };
    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.calls.size(), 1u);
}

TEST(Resume, ContentsAreRightWhicheverRequestFails) {
    // Large enough for all read-ahead slots to be in use and to run dry.
    constexpr std::uint64_t kSize = 3 * MiB + 12'345;
    constexpr ULONG         kRead = 192 * KiB;
    const Bytes expected = Source(0, 0, kSize);

    std::size_t requests = 0;
    {
        FakePeer peer;
        peer.can_start = true;
        Paste  paste(peer, {kSize});
        Stream s = paste.Open(0);
        Bytes  got;
        ASSERT_EQ(ReadRest(s, got, kRead), S_OK);
        ASSERT_TRUE(got == expected);
        requests = peer.calls.size();
    }
    ASSERT_GE(requests, 6u);

    for (std::size_t first = 1; first <= requests; ++first) {
        for (const int count : {1, 2, 6}) {
            for (const std::uint64_t took : {0ull, 8'000ull}) {
                SCOPED_TRACE(::testing::Message() << "answers " << first << " to "
                             << first + count - 1 << " fail after " << took << " ms");
                FakePeer peer;
                peer.can_start = true;
                Paste       paste(peer, {kSize});
                Stream      s = paste.Open(0);
                std::size_t answered = 0;
                peer.on_request = [&](const Call&) {
                    ++answered;
                    return answered > first && answered <= first + count ? Fail(took) : Reply{};
                };
                Bytes got;
                ASSERT_EQ(ReadRest(s, got, kRead), S_OK);
                ASSERT_TRUE(got == expected);
            }
        }
    }
}

TEST(Resume, ContentsAreRightUnderRandomFailuresSeeksAndClones) {
    constexpr std::uint64_t kSize = 2 * MiB + 777;
    const Bytes expected = Source(0, 0, kSize);
    for (std::uint32_t seed = 0; seed < 60; ++seed) {
        SCOPED_TRACE(seed);
        std::mt19937 rng(seed);
        const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
        FakePeer peer;
        peer.can_start = true;
        Paste  paste(peer, {kSize});
        Stream s = paste.Open(0);
        Bytes  first;
        ASSERT_EQ(Read(s, first), S_OK);
        ASSERT_TRUE(first == Source(0, 0, first.size()));
        // Also has a byte of its own, or it may rightly give up sooner.
        Stream clone = s.Clone();
        ASSERT_EQ(ReadHr(clone), S_OK);
        int row = 0;
        peer.on_request = [&](const Call& c) {
            // At most four failures in a row, or the stream may rightly give up.
            if (row < 4 && pick(3) == 0) {
                ++row;
                return pick(4) == 0 ? Reply{S_OK, 0, 0} : Fail(pick(2) * 5'000);
            }
            row = 0;
            return Reply{S_OK, pick(100), pick(4) == 0 ? 1 + pick(c.size) : c.size};
        };
        std::uint64_t pos = first.size();
        for (int step = 0; step < 40; ++step) {
            const Stream& from = step % 5 == 4 ? clone : s;
            if (step % 5 == 4 || pick(6) == 0) {
                const std::uint64_t to = pick(static_cast<std::uint32_t>(kSize));
                SeekTo(from, to);
                if (&from == &s) pos = to;
                Bytes got;
                ASSERT_TRUE(SUCCEEDED(Read(from, got, 1 + pick(300 * KiB))));
                ASSERT_FALSE(got.empty());
                ASSERT_TRUE(std::equal(got.begin(), got.end(), expected.begin() + static_cast<std::ptrdiff_t>(to)));
                if (&from == &s) pos += got.size();
                continue;
            }
            Bytes got;
            ASSERT_TRUE(SUCCEEDED(Read(s, got, 1 + pick(300 * KiB))));
            ASSERT_EQ(got.empty(), pos >= kSize);
            ASSERT_TRUE(std::equal(got.begin(), got.end(), expected.begin() + static_cast<std::ptrdiff_t>(pos)));
            pos += got.size();
        }
    }
}

// ─── A stream without a byte: is the paste interrupted or the file missing? ──

TEST(FreshStream, WithNothingReceivedAnywhereFailsAfterTheFreshRetries) {
    FakePeer peer;
    Paste    paste(peer, {kFile, kFile});
    Stream   s = paste.Open(0);
    peer.on_request = [](const Call&) { return Fail(); };
    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.calls.size(), kFreshAttempts);
    EXPECT_EQ(peer.pauses, (std::vector<std::uint64_t>{250, 500}));
}

TEST(FreshStream, WithNothingReceivedAnywhereFailsAfterTheFreshBudget) {
    struct Case { std::uint64_t took; std::size_t attempts; };
    // 2 s + 250 ms + 2 s passes 3 s on the second attempt.
    for (const Case c : {Case{2'000, 2}, Case{kFreshBudgetMs, 1}, Case{30'000, 1}}) {
        SCOPED_TRACE(c.took);
        FakePeer peer;
        Paste    paste(peer, {kFile});
        Stream   s = paste.Open(0);
        peer.on_request = [&](const Call&) { return Fail(c.took); };
        EXPECT_EQ(ReadHr(s), E_FAIL);
        EXPECT_EQ(peer.calls.size(), c.attempts);
    }
}

TEST(FreshStream, SurvivesAShortHiccup) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    int fail = 2;
    peer.on_request = [&](const Call&) { return fail-- > 0 ? Fail() : Reply{}; };
    Bytes got;
    EXPECT_EQ(ReadRest(s, got), S_OK);
    EXPECT_TRUE(got == Source(0, 0, kFile));
}

TEST(FreshStream, GetsTheFullBudgetWhenAnotherFileReceivedSomethingLately) {
    FakePeer peer;
    Paste    paste(peer, {kFile, kFile});
    Stream   a = paste.Open(0);
    ASSERT_EQ(ReadHr(a), S_OK);
    peer.now += 10'000;
    Stream   b = paste.Open(1);
    const std::uint64_t start = peer.now;
    peer.on_request = [](const Call&) { return Fail(); };   // the probes fail too
    EXPECT_EQ(ReadHr(b), E_FAIL);
    EXPECT_EQ(peer.now - start, kBudgetMs);
}

TEST(FreshStream, CountsOtherFilesOnlyWithinTheBudget) {
    struct Case { std::uint64_t idle; bool interrupted; };
    for (const Case c : {Case{kBudgetMs - 1, true}, Case{kBudgetMs, false}, Case{kBudgetMs + 1, false}}) {
        SCOPED_TRACE(c.idle);
        FakePeer peer;
        Paste    paste(peer, {kFile, kFile});
        Stream   a = paste.Open(0);
        ASSERT_EQ(ReadHr(a), S_OK);
        peer.now += c.idle;
        const std::uint64_t start = peer.now;
        peer.on_request = [](const Call&) { return Fail(); };
        Stream b = paste.Open(1);
        EXPECT_EQ(ReadHr(b), E_FAIL);
        if (c.interrupted) {
            EXPECT_EQ(peer.now - start, kBudgetMs);
        } else {
            EXPECT_EQ(peer.CallsTo(1).size(), kFreshAttempts);
        }
    }
}

TEST(FreshStream, TheLastByteCountsAlsoWhenItCameFromReadAhead) {
    // The age of the last byte is what matters, not that of the last direct read.
    FakePeer peer;
    peer.can_start = true;
    Paste  paste(peer, {8 * MiB, kFile});
    Stream a = paste.Open(0);
    ASSERT_EQ(ReadHr(a), S_OK);
    ASSERT_EQ(ReadHr(a), S_OK);
    peer.now += 50'000;
    const std::size_t before = peer.calls.size();
    for (int i = 0; i < 6; ++i) ASSERT_EQ(ReadHr(a), S_OK);
    for (std::size_t i = before; i < peer.calls.size(); ++i) ASSERT_TRUE(peer.calls[i].started);
    peer.now += 50'000;
    const std::uint64_t start = peer.now;
    peer.on_request = [](const Call&) { return Fail(); };
    Stream b = paste.Open(1);
    EXPECT_EQ(ReadHr(b), E_FAIL);
    EXPECT_EQ(peer.now - start, kBudgetMs);
}

TEST(FreshStream, ACloneCountsWhatTheOriginalReceived) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    Stream clone = s.Clone();
    const std::uint64_t start = peer.now;
    peer.on_request = [](const Call&) { return Fail(); };
    EXPECT_EQ(ReadHr(clone), E_FAIL);
    EXPECT_EQ(peer.now - start, kBudgetMs);
}

TEST(FreshStream, AnotherPasteDoesNotCount) {
    FakePeer peer;
    Paste    one(peer, {kFile}), two(peer, {kFile});
    Stream   a = one.Open(0);
    ASSERT_EQ(ReadHr(a), S_OK);
    peer.ForgetCalls();
    peer.on_request = [](const Call&) { return Fail(); };
    Stream b = two.Open(0);
    EXPECT_EQ(ReadHr(b), E_FAIL);
    EXPECT_EQ(peer.calls.size(), kFreshAttempts);
}

// ─── Checking the link ────────────────────────────────────────────────────

namespace {

// File 0 has received its first chunk; file 1 is about to be read.
struct LivePaste {
    FakePeer peer;
    Paste    paste{peer, {kFile, kFile}};
    Stream   a{paste.Open(0)};
    Stream   b{paste.Open(1)};
    LivePaste() {
        EXPECT_EQ(ReadHr(a), S_OK);
        peer.ForgetCalls();
    }
};

}  // namespace

TEST(LinkCheck, AMissingFileFailsSoonWhileOthersGetThrough) {
    LivePaste p;
    p.peer.on_request = [](const Call& c) { return c.file == 1 ? Fail() : Reply{}; };
    const std::uint64_t start = p.peer.now;
    EXPECT_EQ(ReadHr(p.b), E_FAIL);
    EXPECT_EQ(p.peer.CallsTo(1).size(), kFreshAttempts);
    EXPECT_LT(p.peer.now - start, kFreshBudgetMs);
    // One probe before each retry, for a byte that file 0 has received.
    const auto probes = p.peer.Probes();
    EXPECT_EQ(probes.size(), kFreshAttempts - 1);
    for (const Call& c : probes) {
        EXPECT_EQ(c.file, 0u);
        EXPECT_LT(c.offset, kReadSize);
        // Asking for offset 0 would look like a new paste to the other side.
        EXPECT_GT(c.offset, 0u);
    }
    // File 0 is unaffected, by the failure and by the probes.
    Bytes got = Source(0, 0, kReadSize);
    EXPECT_EQ(ReadRest(p.a, got), S_OK);
    EXPECT_TRUE(got == Source(0, 0, kFile));
}

TEST(LinkCheck, AChangedFileAlsoProvesTheLink) {
    LivePaste p;
    p.peer.on_request = [](const Call& c) {
        return c.file == 1 ? Fail() : Reply{kSourceChangedHr};
    };
    EXPECT_EQ(ReadHr(p.b), E_FAIL);
    EXPECT_EQ(p.peer.CallsTo(1).size(), kFreshAttempts);
}

TEST(LinkCheck, FailuresWithTheLinkDownDoNotCount) {
    LivePaste p;
    const std::uint64_t back = p.peer.now + 45'000;
    p.peer.on_request = [&](const Call& c) { return c.at_ms < back ? Fail() : Reply{}; };
    Bytes got;
    EXPECT_EQ(ReadRest(p.b, got), S_OK);
    EXPECT_TRUE(got == Source(1, 0, kFile));
}

TEST(LinkCheck, AMissingFileFailsSoonAfterTheLinkIsBack) {
    LivePaste p;
    const std::uint64_t back = p.peer.now + 20'000;
    p.peer.on_request = [&](const Call& c) {
        return c.at_ms < back || c.file == 1 ? Fail() : Reply{};
    };
    EXPECT_EQ(ReadHr(p.b), E_FAIL);
    std::size_t after = 0;
    for (const Call& c : p.peer.CallsTo(1)) after += c.at_ms >= back ? 1 : 0;
    EXPECT_EQ(after, 2u);
    EXPECT_LT(p.peer.now, back + 8'000);
}

TEST(LinkCheck, ALongOutageLeavesTheFileItsRetries) {
    // The link comes back when the budget is nearly used up, and the file
    // needs one more try after that.
    LivePaste p;
    const std::uint64_t back = p.peer.now + 58'500;
    int fail = 1;
    p.peer.on_request = [&](const Call& c) {
        if (c.at_ms < back) return Fail();
        return c.file == 1 && fail-- > 0 ? Fail(2'000) : Reply{};
    };
    Bytes got;
    EXPECT_EQ(ReadRest(p.b, got), S_OK);
    EXPECT_TRUE(got == Source(1, 0, kFile));
}

TEST(LinkCheck, AChunkForAnotherFileDuringThePauseNeedsNoProbe) {
    LivePaste p;
    p.peer.on_request   = [](const Call& c) { return c.file == 1 ? Fail() : Reply{}; };
    p.peer.during_pause = [&] { EXPECT_EQ(ReadHr(p.a), S_OK); };
    EXPECT_EQ(ReadHr(p.b), E_FAIL);
    EXPECT_EQ(p.peer.CallsTo(1).size(), kFreshAttempts);
    EXPECT_TRUE(p.peer.Probes().empty());
}

TEST(LinkCheck, NoProbeAfterAnAttemptThatRanLong) {
    struct Case { std::uint64_t took; bool probes; };
    for (const Case c : {Case{kFreshBudgetMs - 1, true}, Case{kFreshBudgetMs, false}, Case{30'000, false}}) {
        SCOPED_TRACE(c.took);
        LivePaste p;
        p.peer.on_request = [&](const Call&) { return Fail(c.took); };
        EXPECT_EQ(ReadHr(p.b), E_FAIL);
        EXPECT_EQ(!p.peer.Probes().empty(), c.probes);
    }
}

TEST(LinkCheck, NoProbeForAStreamWithBytes) {
    LivePaste p;
    ASSERT_EQ(ReadHr(p.b), S_OK);
    p.peer.ForgetCalls();
    p.peer.on_request = [](const Call& c) { return c.file == 1 ? Fail() : Reply{}; };
    const std::uint64_t start = p.peer.now;
    EXPECT_EQ(ReadHr(p.b), E_FAIL);
    EXPECT_TRUE(p.peer.Probes().empty());
    EXPECT_EQ(p.peer.now - start, kBudgetMs);
}

TEST(LinkCheck, NoProbeWhenThePasteIsNotLiveOrCannotPause) {
    {
        LivePaste p;
        p.peer.now += kBudgetMs;
        p.peer.on_request = [](const Call& c) { return c.file == 1 ? Fail() : Reply{}; };
        EXPECT_EQ(ReadHr(p.b), E_FAIL);
        EXPECT_TRUE(p.peer.Probes().empty());
    }
    {
        LivePaste p;
        p.peer.can_pause  = false;
        p.peer.on_request = [](const Call& c) { return c.file == 1 ? Fail() : Reply{}; };
        EXPECT_EQ(ReadHr(p.b), E_FAIL);
        EXPECT_EQ(p.peer.calls.size(), 1u);
    }
}

// ─── The file changed ─────────────────────────────────────────────────────

TEST(SourceChanged, EndsTheStreamAtOnceAndForGood) {
    FakePeer peer;
    Paste    paste(peer, {kFile, kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    peer.on_request = [](const Call&) { return Reply{kSourceChangedHr}; };
    EXPECT_EQ(ReadHr(s), kSourceChangedHr);
    EXPECT_EQ(peer.calls.size(), 1u);
    EXPECT_TRUE(peer.pauses.empty());

    // Even if the peer would answer now.
    peer.on_request = nullptr;
    EXPECT_EQ(ReadHr(s), kSourceChangedHr);
    SeekTo(s, 0);
    EXPECT_EQ(ReadHr(s), kSourceChangedHr);
    SeekTo(s, kFile);
    EXPECT_EQ(ReadHr(s), kSourceChangedHr) << "must not look like a finished file";
    EXPECT_EQ(ReadHr(s.Clone()), kSourceChangedHr);
    EXPECT_EQ(peer.calls.size(), 1u);

    // Another file of the paste goes on.
    Stream other = paste.Open(1);
    Bytes  got;
    EXPECT_EQ(ReadRest(other, got), S_OK);
    EXPECT_TRUE(got == Source(1, 0, kFile));
}

TEST(SourceChanged, EndsAStreamWithoutBytesToo) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    peer.on_request = [](const Call&) { return Reply{kSourceChangedHr}; };
    EXPECT_EQ(ReadHr(s), kSourceChangedHr);
    EXPECT_EQ(peer.calls.size(), 1u);
}

TEST(SourceChanged, EndsARunningRetry) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    int fail = 3;
    peer.on_request = [&](const Call&) { return fail-- > 0 ? Fail() : Reply{kSourceChangedHr}; };
    EXPECT_EQ(ReadHr(s), kSourceChangedHr);
    EXPECT_EQ(peer.pauses.size(), 3u);
}

TEST(SourceChanged, InAReadAheadReplyEndsTheStreamAtThatPlace) {
    // Whichever block carries it: what came before is right, nothing after it
    // is handed out, and it is not asked for again.
    for (const bool first_fails : {false, true}) {
        for (std::uint64_t at = 0; at < 4; ++at) {
            SCOPED_TRACE(::testing::Message() << "block " << at << ", first one fails " << first_fails);
            FakePeer peer;
            peer.can_start = true;
            Paste  paste(peer, {4 * MiB});
            Stream s = paste.Open(0);
            Bytes  got;
            ASSERT_EQ(Read(s, got), S_OK);
            std::uint64_t started = 0, changed_at = 0;
            peer.on_request = [&](const Call& c) {
                if (!c.started) return Reply{};
                const std::uint64_t n = started++;
                if (n == at) {
                    changed_at = c.offset;
                    return Reply{kSourceChangedHr};
                }
                return first_fails && n == 0 ? Fail() : Reply{};
            };
            if (first_fails && at == 0) continue;
            EXPECT_EQ(ReadRest(s, got), kSourceChangedHr);
            EXPECT_LE(got.size(), changed_at);
            EXPECT_TRUE(got == Source(0, 0, got.size()));
            EXPECT_TRUE(peer.pauses.empty());
            const std::size_t calls = peer.calls.size();
            EXPECT_EQ(ReadHr(s), kSourceChangedHr);
            SeekTo(s, 0);
            EXPECT_EQ(ReadHr(s), kSourceChangedHr);
            EXPECT_EQ(peer.calls.size(), calls);
        }
    }
}

TEST(SourceChanged, AProbeAnsweredThatWayDoesNotEndTheProbingStream) {
    LivePaste p;
    int fail = 1;
    p.peer.on_request = [&](const Call& c) {
        if (c.file == 0) return Reply{kSourceChangedHr};
        return fail-- > 0 ? Fail() : Reply{};
    };
    Bytes got;
    EXPECT_EQ(ReadRest(p.b, got), S_OK);
    EXPECT_TRUE(got == Source(1, 0, kFile));
    // File 0 learns it from its own next request.
    EXPECT_EQ(ReadHr(p.a), kSourceChangedHr);
}

// ─── Cancellation ─────────────────────────────────────────────────────────

TEST(ResumeCancel, EndsAPauseAndTheRetriesWithIt) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    peer.on_request   = [](const Call&) { return Fail(); };
    peer.during_pause = [&] { if (peer.pauses.size() == 3) ++peer.epoch; };
    EXPECT_EQ(ReadHr(s), STG_E_REVERTED);
    EXPECT_EQ(peer.calls.size(), 3u);
}

TEST(ResumeCancel, BetweenTwoReadsStopsTheOldStreamsOnly) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    Stream clone = s.Clone();
    ++peer.epoch;
    peer.ForgetCalls();
    EXPECT_EQ(ReadHr(s), STG_E_REVERTED);
    EXPECT_EQ(ReadHr(clone), STG_E_REVERTED);
    EXPECT_EQ(ReadHr(s.Clone()), STG_E_REVERTED) << "a clone is as old as its original";
    EXPECT_TRUE(peer.calls.empty());
    // The files of this paste that were not opened yet end with it; what is
    // put on the clipboard next does not.
    Stream late;
    EXPECT_EQ(paste.TryOpen(0, late), STG_E_REVERTED);
    EXPECT_FALSE(late);
    Paste  next(peer, {kFile});
    Stream fresh = next.Open(0);
    EXPECT_EQ(ReadHr(fresh), S_OK);
}

TEST(ResumeCancel, BlocksReadAheadAreNotHandedOutAfterwards) {
    FakePeer peer;
    peer.can_start = true;
    Paste  paste(peer, {8 * MiB});
    Stream s = paste.Open(0);
    for (int i = 0; i < 3; ++i) ASSERT_EQ(ReadHr(s), S_OK);
    ASSERT_TRUE(peer.calls.back().started);
    ++peer.epoch;
    peer.ForgetCalls();
    EXPECT_EQ(ReadHr(s), STG_E_REVERTED);
    EXPECT_TRUE(peer.calls.empty());
}

TEST(ResumeCancel, QuitDuringAPauseAborts) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    ASSERT_EQ(ReadHr(s), S_OK);
    peer.ForgetCalls();
    peer.pause_hr   = E_ABORT;
    peer.on_request = [](const Call&) { return Fail(); };
    EXPECT_EQ(ReadHr(s), E_ABORT);
    EXPECT_EQ(peer.calls.size(), 1u);
}

TEST(ResumeCancel, RevertedAndAbortAreNotRetried) {
    for (const HRESULT hr : {STG_E_REVERTED, E_ABORT}) {
        for (const bool on_probe : {false, true}) {
            SCOPED_TRACE(::testing::Message() << std::hex << hr << (on_probe ? " on the probe" : ""));
            LivePaste p;
            p.peer.on_request = [&](const Call& c) {
                return c.file == 1 && on_probe ? Fail() : Reply{hr};
            };
            EXPECT_EQ(ReadHr(p.b), hr);
            EXPECT_EQ(p.peer.CallsTo(1).size(), 1u);
            EXPECT_EQ(p.peer.pauses.size(), on_probe ? 1u : 0u);
        }
    }
}

TEST(ResumeCancel, CancelAllWakesAStreamThatIsWaitingToRetry) {
    // The real provider and the real clock: the pause is 60 s long.
    RetryPolicy retry;
    retry.first_pause_ms = retry.max_pause_ms = 60'000;
    retry.budget_ms      = retry.fresh_budget_ms = 120'000;
    HANDLE sent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DispatcherChunkProvider provider([&](const Bytes&) {
        ::SetEvent(sent);
        return false;
    });
    Paste  paste(provider, {kFile}, retry);
    Stream s = paste.Open(0);
    // Whether it comes before or during the pause makes no difference.
    std::thread other([&] {
        ::WaitForSingleObject(sent, 10'000);
        provider.CancelAll();
    });
    const ULONGLONG start = ::GetTickCount64();
    EXPECT_EQ(ReadHr(s), STG_E_REVERTED);
    EXPECT_LT(::GetTickCount64() - start, 20'000u);
    other.join();
    ::CloseHandle(sent);
}

// ─── Reading from the start again ─────────────────────────────────────────
//
// A request for offset 0 may give the reader a newer version of the file.

TEST(ReadAgain, TheStartDropsWhatWasReadAhead) {
    FakePeer peer;
    peer.can_start = true;
    constexpr std::uint64_t kSize = 3 * MiB + 11;
    Paste  paste(peer, {kSize});
    Stream s = paste.Open(0);
    for (int i = 0; i < 3; ++i) ASSERT_EQ(ReadHr(s), S_OK);
    ASSERT_TRUE(peer.calls.back().started);
    peer.version = 1;
    SeekTo(s, 0);
    Bytes got;
    EXPECT_EQ(ReadRest(s, got), S_OK);
    EXPECT_TRUE(got == Version(1, 0, kSize));
}

TEST(ReadAgain, NeverMixesVersions) {
    constexpr std::uint64_t kSize = 2 * MiB + 5;
    for (std::uint32_t seed = 0; seed < 40; ++seed) {
        SCOPED_TRACE(seed);
        std::mt19937 rng(seed);
        const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
        FakePeer peer;
        peer.can_start = true;
        int row = 0;
        peer.on_request = [&](const Call&) {
            // One failure more and a stream without a byte may give up.
            row = pick(4) == 0 && row < 2 ? row + 1 : 0;
            return row > 0 ? Fail() : Reply{};
        };
        Paste  paste(peer, {kSize});
        Stream s = paste.Open(0);
        for (std::size_t version = 0; version < 6; ++version) {
            peer.version = version;
            SeekTo(s, 0);
            const std::uint64_t stop = version == 5 ? kSize : pick(static_cast<std::uint32_t>(kSize));
            Bytes got;
            do {
                Bytes part;
                ASSERT_TRUE(SUCCEEDED(Read(s, part, 1 + pick(400 * KiB))));
                ASSERT_FALSE(part.empty());
                got.insert(got.end(), part.begin(), part.end());
            } while (got.size() < stop);
            ASSERT_TRUE(got == Version(version, 0, got.size())) << version;
        }
    }
}

TEST(ReadAgain, NoRetryOrProbeAsksForTheStartOfAFileThatIsUnderWay) {
    // Also when the first reply is a single byte.
    for (const std::uint32_t first : {1u, kReadSize}) {
        SCOPED_TRACE(first);
        FakePeer peer;
        peer.can_start = true;
        peer.on_request = [&](const Call& c) { return Reply{S_OK, 0, c.offset == 0 ? first : UINT32_MAX}; };
        Paste  paste(peer, {4 * MiB, kFile});
        Stream a = paste.Open(0), b = paste.Open(1);
        for (int i = 0; i < 3; ++i) ASSERT_EQ(ReadHr(a), S_OK);
        peer.ForgetCalls();
        peer.on_request = [](const Call&) { return Fail(); };
        EXPECT_EQ(ReadHr(b), E_FAIL);
        EXPECT_FALSE(peer.Probes().empty());
        for (int i = 0; i < 6 && SUCCEEDED(ReadHr(a)); ++i) {}
        for (const Call& c : peer.CallsTo(0)) EXPECT_GT(c.offset, 0u);
    }
}

// ─── Waiting for an older request to get out of the way ───────────────────

TEST(InLine, TheTimeIsNotChargedToTheFreshBudget) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    bool first = true;
    peer.on_request = [&](const Call&) {
        return Reply{E_FAIL, 0, 0, std::exchange(first, false) ? 25'000u : 0u};
    };
    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.calls.size(), kFreshAttempts);
}

TEST(InLine, TheTimeIsNotChargedForARetryEither) {
    FakePeer peer;
    Paste    paste(peer, {kFile});
    Stream   s = paste.Open(0);
    int n = 0;
    peer.on_request = [&](const Call&) { return Reply{E_FAIL, 0, 0, ++n == 2 ? 25'000u : 0u}; };
    EXPECT_EQ(ReadHr(s), E_FAIL);
    EXPECT_EQ(peer.calls.size(), kFreshAttempts);
}

TEST(InLine, TheTimeIsNotChargedForACheckOfTheLinkEither) {
    std::size_t attempts[2]{};
    for (const bool in_line : {false, true}) {
        FakePeer peer;
        Paste    paste(peer, {kFile, kFile});
        Stream   a = paste.Open(0), b = paste.Open(1);
        ASSERT_EQ(ReadHr(a), S_OK);
        // A check asks for one byte.
        peer.on_request = [&](const Call& c) { return Reply{E_FAIL, 0, 0, in_line && c.size == 1 ? 25'000u : 0u}; };
        EXPECT_EQ(ReadHr(b), E_FAIL);
        EXPECT_FALSE(peer.Probes().empty());
        attempts[in_line] = peer.CallsTo(1).size();
    }
    EXPECT_EQ(attempts[0], attempts[1]);
}

TEST(InLine, TheTimeIsNotChargedForReadAheadEither) {
    // After the link is lost the blocks already asked for are waited for first.
    std::size_t attempts[2]{};
    for (const bool in_line : {false, true}) {
        FakePeer peer;
        peer.can_start = true;
        Paste  paste(peer, {8 * MiB});
        Stream s = paste.Open(0);
        ASSERT_EQ(ReadHr(s), S_OK);
        std::size_t started = 0;
        peer.on_request = [&](const Call& c) {
            started += c.started;
            return Reply{E_FAIL, 0, 0, in_line && c.started ? 15'000u : 0u};
        };
        HRESULT hr = S_OK;
        for (int i = 0; i < 10 && hr == S_OK; ++i) hr = ReadHr(s);
        EXPECT_EQ(hr, E_FAIL);
        EXPECT_GT(started, 1u);
        attempts[in_line] = peer.calls.size();
    }
    EXPECT_EQ(attempts[0], attempts[1]);
}

TEST(InLine, ItDoesNotMakeTheLinkLookSlow) {
    // A block that takes 3 s to arrive stops the read-ahead; one that waited
    // for its turn does not.
    for (const bool in_line : {true, false}) {
        SCOPED_TRACE(in_line);
        FakePeer peer;
        peer.can_start = true;
        Paste  paste(peer, {8 * MiB});
        Stream s = paste.Open(0);
        ASSERT_EQ(ReadHr(s), S_OK);
        bool first = true;
        peer.on_request = [&](const Call& c) {
            if (!c.started || !std::exchange(first, false)) return Reply{};
            return Reply{S_OK, in_line ? 0u : 5'000u, UINT32_MAX, in_line ? 5'000u : 0u};
        };
        ASSERT_EQ(ReadHr(s), S_OK);
        const std::size_t before = peer.calls.size();
        for (int i = 0; i < 3; ++i) ASSERT_EQ(ReadHr(s), S_OK);
        EXPECT_EQ(peer.calls.size() > before, in_line);
    }
}

// ─── A second paste while requests of the first are still on their way ────

namespace {

// The parent at the end of a real provider. Requests made from HoldFrom() on
// stay unanswered until nothing else arrives; an answer carries the version
// that was current when its request came in.
class SlowParent {
public:
    SlowParent() : provider_([this](const Bytes& frame) { return Take(frame); }) {
        thread_ = std::thread([this] { Run(); });
    }
    ~SlowParent() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    DispatcherChunkProvider& provider() { return provider_; }
    void HoldFrom(std::uint64_t offset) { std::lock_guard<std::mutex> lock(mu_); hold_from_ = offset; }
    // The file changed; requests from now on are answered at once.
    void NextVersion() { std::lock_guard<std::mutex> lock(mu_); ++version_; hold_from_ = UINT64_MAX; }
    std::size_t held() const { std::lock_guard<std::mutex> lock(mu_); return held_.size(); }
    std::uint64_t first_held() const { std::lock_guard<std::mutex> lock(mu_); return held_.front().offset; }
    std::size_t duplicates() const { std::lock_guard<std::mutex> lock(mu_); return duplicates_; }

private:
    struct Item {
        std::uint64_t offset;
        std::uint32_t size;
        std::size_t   version;
    };
    bool Take(const Bytes& frame) {
        namespace codec = leviathan::clipboard_helper::dispatch_codec;
        codec::ParsedHelperMessage    outer;
        codec::ParsedFileChunkRequest req;
        if (!codec::ParseHelperMessage(frame, outer) ||
            !codec::ParseFileChunkRequest(outer.file_chunk_request_ptr, outer.file_chunk_request_len, req)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto* list : {&ready_, &held_}) {
            for (const Item& i : *list) duplicates_ += i.offset == req.offset ? 1 : 0;
        }
        (req.offset >= hold_from_ ? held_ : ready_).push_back({req.offset, req.size, version_});
        cv_.notify_all();
        return true;
    }
    void Run() {
        std::unique_lock<std::mutex> lock(mu_);
        while (!stop_) {
            const bool busy = cv_.wait_for(lock, std::chrono::milliseconds(20),
                                           [this] { return stop_ || !ready_.empty(); });
            if (stop_) return;
            auto& from = busy ? ready_ : held_;
            // Held ones are due only once the second paste is stuck on them.
            if (from.empty() || (!busy && version_ == 0)) continue;
            const Item item = from.front();
            from.erase(from.begin());
            lock.unlock();
            provider_.DeliverChunk("tx", "0", item.offset, Version(item.version, item.offset, item.size), false, "");
            lock.lock();
        }
    }

    mutable std::mutex      mu_;
    std::condition_variable cv_;
    std::vector<Item>       ready_, held_;
    std::uint64_t           hold_from_{UINT64_MAX};
    std::size_t             version_{0};
    std::size_t             duplicates_{0};
    bool                    stop_{false};
    DispatcherChunkProvider provider_;
    std::thread             thread_;
};

}  // namespace

TEST(PasteTwice, TheSecondGetsOneVersionAlthoughOldChunksArriveMeanwhile) {
    constexpr std::uint64_t kSize = 2 * MiB;
    enum class Second { NewObject, SameObject, SameStream };
    for (const Second second : {Second::NewObject, Second::SameObject, Second::SameStream}) {
        SCOPED_TRACE(static_cast<int>(second));
        SlowParent parent;
        Paste      paste(parent.provider(), {kSize});
        Stream     one = paste.Open(0);
        ASSERT_EQ(ReadHr(one), S_OK);
        // The second read is answered; what it reads ahead is not.
        parent.HoldFrom(kReadSize + 1);
        ASSERT_EQ(ReadHr(one), S_OK);
        ASSERT_GE(parent.held(), 3u);

        parent.NextVersion();
        Paste  other(parent.provider(), {kSize});
        Stream two;
        if (second == Second::SameStream) {
            SeekTo(one, 0);
            two = std::move(one);
        } else {
            one = Stream();   // the first paste ends here
            two = (second == Second::NewObject ? other : paste).Open(0);
        }
        Bytes got;
        EXPECT_EQ(ReadRest(two, got), S_OK);
        ASSERT_EQ(got.size(), kSize);
        for (std::uint64_t at = 0; at < kSize; at += kReadSize) {
            const Bytes part(got.begin() + static_cast<std::ptrdiff_t>(at),
                             got.begin() + static_cast<std::ptrdiff_t>(at + kReadSize));
            ASSERT_TRUE(part == Version(1, at, kReadSize))
                << at << (part == Version(0, at, kReadSize) ? " is from the old version" : " is garbage");
        }
        EXPECT_EQ(parent.duplicates(), 0u);
    }
}

TEST(PasteTwice, AReaderThatDoesNotBeginAtTheStartGetsNoOldChunksEither) {
    // Neither those asked for before it was opened, nor later ones of another
    // paste.
    constexpr std::uint64_t kSize = 2 * MiB;
    for (const bool same_object : {true, false}) {
        SCOPED_TRACE(same_object ? "same object, opened later" : "new object, opened earlier");
        SlowParent parent;
        Paste      paste(parent.provider(), {kSize}), other(parent.provider(), {kSize});
        Stream     one = paste.Open(0), two;
        if (!same_object) two = other.Open(0);
        ASSERT_EQ(ReadHr(one), S_OK);
        parent.HoldFrom(kReadSize + 1);
        ASSERT_EQ(ReadHr(one), S_OK);
        ASSERT_GE(parent.held(), 3u);
        const std::uint64_t from = parent.first_held();

        parent.NextVersion();
        if (same_object) two = paste.Open(0);
        SeekTo(two, from);
        Bytes got;
        EXPECT_EQ(ReadRest(two, got), S_OK);
        EXPECT_TRUE(got == Version(1, from, static_cast<std::uint32_t>(kSize - from)));
        EXPECT_EQ(parent.duplicates(), 0u);
    }
}
