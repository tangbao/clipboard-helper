// virtual_file_stream_test.cpp — read-ahead rules of VirtualFileStream, the
// IStream a paste target gets for CFSTR_FILECONTENTS.
//
// The stream is reached the way OLE reaches it (CreateVirtualClipboardDataObject
// -> GetData), but nothing is put on the clipboard. ScriptedProvider plays the
// parent: it serves position-dependent bytes, can be told to answer a request
// badly, and records every request so the tests can check how many were
// outstanding and which ranges were asked for. Everything runs on one thread.

#include <windows.h>
#include <ole2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "chunk_provider.h"
#include "clipboard_ops.h"
#include "dispatch_codec.h"
#include "virtual_file_provider.h"

namespace codec = leviathan::clipboard_helper::dispatch_codec;

using leviathan::clipboard_helper::ChunkProvider;
using leviathan::clipboard_helper::ChunkRequest;
using leviathan::clipboard_helper::CreateVirtualClipboardDataObject;
using leviathan::clipboard_helper::DispatcherChunkProvider;
using leviathan::clipboard_helper::GetCfFileContents;
using leviathan::clipboard_helper::VirtualFileSpec;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t KiB = 1024;
constexpr std::uint64_t MiB = 1024 * KiB;
constexpr std::uint64_t GiB = 1024 * MiB;

// File contents: every 8-byte word depends on its own offset, so bytes from
// the wrong place never look right.
void FillSource(std::uint64_t offset, std::uint8_t* dst, std::size_t len) {
    std::size_t i = 0;
    while (i < len) {
        const std::uint64_t at   = offset + i;
        std::uint64_t       word = (at / 8 + 1) * 0x9E3779B97F4A7C15ull;
        word ^= word >> 29;
        const std::size_t   skip = static_cast<std::size_t>(at % 8);
        const std::size_t   n    = std::min<std::size_t>(8 - skip, len - i);
        std::uint8_t        raw[8];
        std::memcpy(raw, &word, sizeof(raw));
        std::memcpy(dst + i, raw + skip, n);
        i += n;
    }
}

Bytes Source(std::uint64_t offset, std::size_t len) {
    Bytes b(len);
    if (len > 0) FillSource(offset, b.data(), len);
    return b;
}

struct Call {
    std::uint64_t offset{0};
    std::uint32_t size{0};
    bool          started{false};  // StartChunk rather than FetchChunk
};

struct Reply {
    HRESULT       hr{S_OK};
    std::uint64_t bytes{UINT64_MAX};  // clipped to the request, see `oversize`
    bool          oversize{false};    // append junk behind what was asked for
};

class ScriptedProvider : public ChunkProvider {
public:
    explicit ScriptedProvider(std::uint64_t file_size) : file_size_(file_size) {}

    // Decides the answer to a request; the default answers in full.
    std::function<Reply(const Call&)> on_request;
    // Whether StartChunk works for this request.
    std::function<bool(const Call&)>  can_start;
    // Runs while a started request is being waited for, like the STA pump.
    std::function<void()>             during_wait;

    std::vector<Call> calls;
    std::size_t       max_outstanding{0};
    std::size_t       duplicates{0};
    std::size_t       past_eof{0};
    std::size_t       empty_requests{0};
    std::size_t       waited_twice{0};
    std::size_t       abandoned{0};

    std::size_t outstanding() const { return in_flight_.size(); }
    std::size_t Started() const { return Count(true); }
    std::size_t Fetched() const { return Count(false); }
    std::size_t FetchedAt(std::uint64_t offset) const {
        return static_cast<std::size_t>(std::count_if(
            calls.begin(), calls.end(),
            [offset](const Call& c) { return !c.started && c.offset == offset; }));
    }
    std::uint64_t BytesRequested() const {
        std::uint64_t n = 0;
        for (const Call& c : calls) n += c.size;
        return n;
    }

    HRESULT FetchChunk(const std::string& transfer_id, const std::string& file_id,
                       std::uint64_t offset, std::uint32_t size, Bytes& out,
                       bool& out_is_last) override {
        const Call call{offset, size, false};
        Record(transfer_id, file_id, call);
        return Answer(call, out, out_is_last);
    }

    std::unique_ptr<ChunkRequest> StartChunk(const std::string& transfer_id,
                                             const std::string& file_id,
                                             std::uint64_t offset,
                                             std::uint32_t size) override {
        const Call call{offset, size, true};
        if (can_start && !can_start(call)) return nullptr;
        Record(transfer_id, file_id, call);
        in_flight_.insert(offset);
        max_outstanding = std::max(max_outstanding, in_flight_.size());
        return std::make_unique<Request>(this, call);
    }

private:
    class Request final : public ChunkRequest {
    public:
        Request(ScriptedProvider* owner, const Call& call) : owner_(owner), call_(call) {}
        ~Request() override {
            if (waited_) return;
            ++owner_->abandoned;
            owner_->Land(call_.offset);
        }
        HRESULT Wait(Bytes& out, bool& out_is_last) override {
            if (waited_) {
                ++owner_->waited_twice;
                return E_UNEXPECTED;
            }
            if (owner_->during_wait) owner_->during_wait();
            waited_ = true;
            owner_->Land(call_.offset);
            return owner_->Answer(call_, out, out_is_last);
        }

    private:
        ScriptedProvider* owner_;
        Call              call_;
        bool              waited_{false};
    };

    std::size_t Count(bool started) const {
        return static_cast<std::size_t>(std::count_if(
            calls.begin(), calls.end(),
            [started](const Call& c) { return c.started == started; }));
    }

    void Record(const std::string& transfer_id, const std::string& file_id, const Call& call) {
        EXPECT_EQ(transfer_id, "tx");
        EXPECT_EQ(file_id, "f0");
        calls.push_back(call);
        if (call.size == 0) ++empty_requests;
        if (call.offset + call.size > file_size_) ++past_eof;
        if (in_flight_.count(call.offset) != 0) ++duplicates;
    }

    void Land(std::uint64_t offset) {
        const auto it = in_flight_.find(offset);
        if (it != in_flight_.end()) in_flight_.erase(it);
    }

    HRESULT Answer(const Call& call, Bytes& out, bool& out_is_last) {
        out.clear();
        out_is_last = false;
        const Reply reply = on_request ? on_request(call) : Reply{};
        if (FAILED(reply.hr)) return reply.hr;
        const std::uint64_t n = reply.oversize
            ? call.size + 4096 : std::min<std::uint64_t>(reply.bytes, call.size);
        out.resize(static_cast<std::size_t>(n));
        if (n > 0) FillSource(call.offset, out.data(), out.size());
        if (reply.oversize) std::fill(out.begin() + call.size, out.end(), std::uint8_t{0xBB});
        out_is_last = call.offset + n >= file_size_;
        return S_OK;
    }

    std::uint64_t                file_size_;
    std::multiset<std::uint64_t> in_flight_;
};

// Owns the IStream for a one-file data object.
class Stream {
public:
    Stream(ChunkProvider& provider, std::uint64_t size) {
        VirtualFileSpec spec;
        spec.name    = L"file.bin";
        spec.size    = size;
        spec.file_id = "f0";
        IDataObject* object = nullptr;
        if (FAILED(CreateVirtualClipboardDataObject({spec}, "tx", &provider, &object))) return;
        FORMATETC fe{};
        fe.cfFormat = static_cast<CLIPFORMAT>(GetCfFileContents());
        fe.dwAspect = DVASPECT_CONTENT;
        fe.lindex   = 0;
        fe.tymed    = TYMED_ISTREAM;
        STGMEDIUM medium{};
        if (SUCCEEDED(object->GetData(&fe, &medium))) stream_ = medium.pstm;
        object->Release();
    }
    explicit Stream(IStream* stream) : stream_(stream) {}
    ~Stream() { Release(); }
    Stream(const Stream&)            = delete;
    Stream& operator=(const Stream&) = delete;

    explicit operator bool() const { return stream_ != nullptr; }
    IStream* operator->() const { return stream_; }
    void Release() {
        if (stream_ != nullptr) stream_->Release();
        stream_ = nullptr;
    }

private:
    IStream* stream_{nullptr};
};

struct ReadResult {
    HRESULT hr{E_UNEXPECTED};
    ULONG   got{0};
    Bytes   data;                   // the `got` bytes
    bool    wrote_past_got{false};  // buffer touched behind the reported bytes
};

ReadResult Read(IStream* stream, std::uint32_t cb) {
    constexpr std::uint8_t kFill  = 0xCD;
    constexpr std::size_t  kGuard = 64;
    ReadResult r;
    Bytes      buf(static_cast<std::size_t>(cb) + kGuard, kFill);
    r.got = 0xFFFFFFFFu;  // Read has to overwrite this even when it fails
    r.hr  = stream->Read(buf.data(), cb, &r.got);
    if (r.got > cb) {
        ADD_FAILURE() << "pcbRead=" << r.got << " for a read of " << cb;
        r.got = 0;
    }
    for (std::size_t i = cb; i < buf.size(); ++i) r.wrote_past_got |= buf[i] != kFill;
    buf.resize(r.got);
    r.data = std::move(buf);
    return r;
}

std::uint64_t Position(IStream* stream) {
    ULARGE_INTEGER at{};
    EXPECT_EQ(stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_CUR, &at), S_OK);
    return at.QuadPart;
}

void SeekTo(IStream* stream, std::uint64_t offset) {
    LARGE_INTEGER move{};
    move.QuadPart = static_cast<LONGLONG>(offset);
    ULARGE_INTEGER at{};
    ASSERT_EQ(stream->Seek(move, STREAM_SEEK_SET, &at), S_OK);
    ASSERT_EQ(at.QuadPart, offset);
}

// One read that has to succeed at `pos`: the right bytes, at least one of
// them, and S_FALSE exactly when the file is finished. Advances `pos`.
::testing::AssertionResult ReadGood(IStream* stream, std::uint32_t cb,
                                    std::uint64_t file_size, std::uint64_t& pos) {
    const ReadResult r = Read(stream, cb);
    const auto where = [&]() {
        return ::testing::AssertionFailure() << "read of " << cb << " at " << pos << " of "
                                             << file_size << ": ";
    };
    if (FAILED(r.hr)) return where() << "hr=0x" << std::hex << r.hr;
    if (r.wrote_past_got) return where() << "wrote past the caller's buffer";
    if (r.got == 0) return where() << "no bytes before the end of the file";
    if (pos + r.got > file_size) return where() << "read past the end of the file";
    if (r.data != Source(pos, r.got)) return where() << "wrong contents";
    pos += r.got;
    const HRESULT want = pos == file_size ? S_FALSE : S_OK;
    if (r.hr != want) return where() << "hr=" << r.hr << " with pos now " << pos;
    if (Position(stream) != pos) return where() << "position does not match pcbRead";
    return ::testing::AssertionSuccess();
}

// Reads from `pos` to the end and checks the end-of-file answer.
::testing::AssertionResult ReadToEnd(IStream* stream, std::uint32_t cb,
                                     std::uint64_t file_size, std::uint64_t pos = 0) {
    while (pos < file_size) {
        const auto ok = ReadGood(stream, cb, file_size, pos);
        if (!ok) return ok;
    }
    const ReadResult end = Read(stream, cb);
    if (end.hr != S_FALSE || end.got != 0) {
        return ::testing::AssertionFailure()
               << "read at EOF: hr=" << end.hr << " got=" << end.got;
    }
    return ::testing::AssertionSuccess();
}

// Rules that hold for every stream whatever the consumer does.
void ExpectPolite(const ScriptedProvider& p) {
    EXPECT_LE(p.max_outstanding, 4u) << "too many requests in flight";
    EXPECT_EQ(p.duplicates, 0u) << "an offset was requested while already in flight";
    EXPECT_EQ(p.past_eof, 0u) << "a request reached past the end of the file";
    EXPECT_EQ(p.empty_requests, 0u);
    EXPECT_EQ(p.waited_twice, 0u);
}

Reply Fail(HRESULT hr) { return Reply{hr, 0, false}; }
Reply Short(std::uint64_t bytes) { return Reply{S_OK, bytes, false}; }

}  // namespace

// ─── Contents ─────────────────────────────────────────────────────────────

TEST(VirtualFileStreamContents, SequentialReadsMatchTheSource) {
    const std::uint64_t files[] = {
        1, 2, 4095, 4096, 65536, 256 * KiB - 1, 256 * KiB, 256 * KiB + 1, 512 * KiB,
        MiB - 1, MiB, MiB + 1, MiB + 256 * KiB, 4 * MiB, 5 * MiB + 12345};
    const std::uint32_t reads[] = {
        4096, 65536, 100001, 256 * 1024, 256 * 1024 + 1, 1024 * 1024, 1024 * 1024 + 1,
        3 * 1024 * 1024, 16 * 1024 * 1024};
    for (const std::uint64_t size : files) {
        for (const std::uint32_t cb : reads) {
            SCOPED_TRACE(::testing::Message() << "file=" << size << " read=" << cb);
            ScriptedProvider provider(size);
            Stream           stream(provider, size);
            ASSERT_TRUE(stream);
            ASSERT_TRUE(ReadToEnd(stream.operator->(), cb, size));
            ExpectPolite(provider);
            // Prompt, full answers: nothing may be fetched twice or left over.
            EXPECT_EQ(provider.BytesRequested(), size);
            EXPECT_EQ(provider.outstanding(), 0u);
        }
    }
}

TEST(VirtualFileStreamContents, OneByteReadsAcrossABlockBoundary) {
    // The first block starts at 1 because the first read fetches directly.
    const std::uint64_t size = 256 * KiB + 40;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 1, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 1, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 256 * 1024 - 20, size, pos));
    while (pos < size) ASSERT_TRUE(ReadGood(stream.operator->(), 1, size, pos));
    ExpectPolite(provider);
}

TEST(VirtualFileStreamContents, ChangingReadSizesMatchTheSource) {
    const std::uint64_t size = 6 * MiB + 77;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    const std::uint32_t sizes[] = {17, 4096, 2 * 1024 * 1024, 1, 300000, 65536, 1024 * 1024};
    std::uint64_t       pos     = 0;
    for (std::size_t i = 0; pos < size; ++i) {
        ASSERT_TRUE(ReadGood(stream.operator->(), sizes[i % std::size(sizes)], size, pos));
    }
    ExpectPolite(provider);
    EXPECT_EQ(provider.BytesRequested(), size);
}

TEST(VirtualFileStreamContents, OffsetsAboveFourGiB) {
    const std::uint64_t size  = 4 * GiB + 3 * MiB + 5;
    const std::uint64_t start = 4 * GiB - 700 * KiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    SeekTo(stream.operator->(), start);
    ASSERT_TRUE(ReadToEnd(stream.operator->(), 256 * 1024, size, start));
    ExpectPolite(provider);
    EXPECT_EQ(provider.BytesRequested(), size - start);
    EXPECT_GT(provider.Started(), 0u);
}

TEST(VirtualFileStreamContents, EmptyFileAsksForNothing) {
    ScriptedProvider provider(0);
    Stream           stream(provider, 0);
    ASSERT_TRUE(stream);
    const ReadResult r = Read(stream.operator->(), 4096);
    EXPECT_EQ(r.hr, S_FALSE);
    EXPECT_EQ(r.got, 0u);
    EXPECT_TRUE(provider.calls.empty());
}

TEST(VirtualFileStreamContents, ByteCountPointerIsOptional) {
    const std::uint64_t size = 300 * KiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    Bytes all(static_cast<std::size_t>(size));
    ASSERT_EQ(stream->Read(all.data(), 1000, nullptr), S_OK);
    ASSERT_EQ(stream->Read(all.data() + 1000, 1000, nullptr), S_OK);
    ASSERT_GT(provider.Started(), 0u);
    std::uint64_t pos = 2000;
    EXPECT_TRUE(ReadGood(stream.operator->(), 1000, size, pos));
    all.resize(2000);
    EXPECT_EQ(all, Source(0, 2000));
}

// ─── When read-ahead starts, and how far it goes ──────────────────────────

TEST(VirtualFileStreamReadAhead, FirstReadAsksOnlyForItself) {
    const std::uint64_t size = 8 * MiB;
    for (const std::uint64_t at : {std::uint64_t{0}, 3 * MiB}) {
        for (const std::uint32_t cb : {16u, 65536u, 2u * 1024 * 1024}) {
            SCOPED_TRACE(::testing::Message() << "at=" << at << " read=" << cb);
            ScriptedProvider provider(size);
            Stream           stream(provider, size);
            ASSERT_TRUE(stream);
            SeekTo(stream.operator->(), at);
            std::uint64_t pos = at;
            ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos));
            EXPECT_EQ(provider.Started(), 0u);
            ASSERT_EQ(provider.calls.size(), 1u);
            EXPECT_EQ(provider.calls[0].offset, at);
            EXPECT_EQ(provider.calls[0].size, cb);
        }
    }
}

TEST(VirtualFileStreamReadAhead, WholeFileInOneReadIsOneRequest) {
    const std::uint64_t size = 700 * KiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    ASSERT_TRUE(ReadToEnd(stream.operator->(), 1024 * 1024, size));
    EXPECT_EQ(provider.calls.size(), 1u);
    EXPECT_EQ(provider.Started(), 0u);
}

TEST(VirtualFileStreamReadAhead, ScatteredReadsNeverStartIt) {
    const std::uint64_t size = 8 * MiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    for (const std::uint64_t at : {0 * MiB, 5 * MiB, 2 * MiB, 7 * MiB, 0 * MiB}) {
        SeekTo(stream.operator->(), at);
        std::uint64_t pos = at;
        ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    }
    EXPECT_EQ(provider.Started(), 0u);
}

TEST(VirtualFileStreamReadAhead, SecondSequentialReadKeepsFourInFlight) {
    // Losing the pipelining would pass every contents test, only slower.
    const std::uint64_t size = 16 * MiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 1024 * 1024, size, pos));
    ASSERT_EQ(provider.outstanding(), 0u);
    while (pos < 8 * MiB) {
        ASSERT_TRUE(ReadGood(stream.operator->(), 1024 * 1024, size, pos));
        EXPECT_EQ(provider.outstanding(), 4u) << "at " << pos;
    }
    EXPECT_EQ(provider.max_outstanding, 4u);
    EXPECT_EQ(provider.Fetched(), 1u) << "only the first read is a direct fetch";
}

TEST(VirtualFileStreamReadAhead, RequestsStayWithinWhatAPeerAnswers) {
    // Peers cap a reply at 1 MiB; a larger block would always come back short.
    const std::uint64_t size = 20 * MiB + 3;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    ASSERT_TRUE(ReadToEnd(stream.operator->(), 6 * 1024 * 1024, size));
    ASSERT_GT(provider.Started(), 4u);
    for (const Call& c : provider.calls) {
        if (c.started) EXPECT_LE(c.size, MiB) << "at " << c.offset;
    }
    ExpectPolite(provider);
}

// ─── Seek ─────────────────────────────────────────────────────────────────

TEST(VirtualFileStreamSeek, ReadsAroundThePrefetchedRangeAreRight) {
    const std::uint64_t size = 4 * MiB;
    // After two 64 KiB reads the blocks cover 64 KiB .. 64 KiB + 1 MiB.
    const std::uint64_t targets[] = {
        0,                         // before every block
        64 * KiB,                  // start of the block being consumed
        100 * KiB,                 // its consumed part
        128 * KiB,                 // no movement at all
        320 * KiB - 1,             // last byte of a block
        320 * KiB,                 // start of a block still in flight
        320 * KiB + 777,           // inside it
        (64 + 1024) * KiB - 1,     // last prefetched byte
        (64 + 1024) * KiB,         // just behind the last block
        3 * MiB};                  // far away
    for (const std::uint64_t target : targets) {
        for (const std::uint32_t cb : {1000u, 300000u, 3u * 1024 * 1024}) {
            SCOPED_TRACE(::testing::Message() << "target=" << target << " read=" << cb);
            ScriptedProvider provider(size);
            Stream           stream(provider, size);
            ASSERT_TRUE(stream);
            std::uint64_t pos = 0;
            ASSERT_TRUE(ReadGood(stream.operator->(), 65536, size, pos));
            ASSERT_TRUE(ReadGood(stream.operator->(), 65536, size, pos));
            ASSERT_GT(provider.outstanding(), 0u);

            SeekTo(stream.operator->(), target);
            pos = target;
            for (int i = 0; i < 6 && pos < size; ++i) {
                ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos));
            }
            // And back into what was read before.
            SeekTo(stream.operator->(), 90 * KiB);
            ASSERT_TRUE(ReadToEnd(stream.operator->(), 1024 * 1024, size, 90 * KiB));
            ExpectPolite(provider);
        }
    }
}

TEST(VirtualFileStreamSeek, PastTheEndReadsNothing) {
    const std::uint64_t size = 2 * MiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    SeekTo(stream.operator->(), size + 10);
    const ReadResult r = Read(stream.operator->(), 4096);
    EXPECT_EQ(r.hr, S_FALSE);
    EXPECT_EQ(r.got, 0u);
    SeekTo(stream.operator->(), 8192);
    EXPECT_TRUE(ReadToEnd(stream.operator->(), 65536, size, 8192));
    ExpectPolite(provider);
}

TEST(VirtualFileStreamSeek, RandomSeeksReadsAndRepliesStayCorrect) {
    // Seeks, read sizes and reply shapes mixed. A direct fetch always gives
    // some bytes and a prefetch may fail outright, so every read must succeed.
    const std::uint64_t size = 3 * MiB + 777;
    for (std::uint32_t seed = 1; seed <= 30; ++seed) {
        SCOPED_TRACE(::testing::Message() << "seed=" << seed);
        std::mt19937     rng(seed);
        ScriptedProvider provider(size);
        // Clean replies in a third of the runs, or read-ahead is soon off.
        const bool clean = seed % 3 == 0;
        provider.on_request = [&](const Call& c) -> Reply {
            if (clean) return Reply{};
            switch (rng() % 12) {
                case 0:  return Short(1 + rng() % c.size);
                case 1:  return Reply{S_OK, 0, true};
                case 2:  return c.started ? Short(0) : Reply{};
                case 3:  return c.started ? Fail(E_FAIL) : Reply{};
                default: return Reply{};
            }
        };
        Stream stream(provider, size);
        ASSERT_TRUE(stream);
        std::uint64_t pos = 0;
        for (int op = 0; op < 40; ++op) {
            if (pos >= size || rng() % 5 == 0) {
                pos = rng() % size;
                SeekTo(stream.operator->(), pos);
            }
            const std::uint32_t cb = 1 + rng() % (rng() % 4 == 0 ? 1500000u : 90000u);
            ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos)) << "op " << op;
        }
        ExpectPolite(provider);
        stream.Release();
        EXPECT_EQ(provider.outstanding(), 0u);
    }
}

// ─── Replies that are not what was asked for ──────────────────────────────

TEST(VirtualFileStreamReplies, ShortRepliesLoseNothing) {
    // A peer that caps its replies below the block size.
    const std::uint64_t size = 2 * MiB + 9;
    for (const std::uint64_t cap : {std::uint64_t{9000}, 100 * KiB, 256 * KiB - 1}) {
        for (const std::uint32_t cb : {65536u, 512u * 1024, 3u * 1024 * 1024}) {
            SCOPED_TRACE(::testing::Message() << "cap=" << cap << " read=" << cb);
            ScriptedProvider provider(size);
            provider.on_request = [cap](const Call&) { return Short(cap); };
            Stream stream(provider, size);
            ASSERT_TRUE(stream);
            ASSERT_TRUE(ReadToEnd(stream.operator->(), cb, size));
            ExpectPolite(provider);
        }
    }
}

TEST(VirtualFileStreamReplies, OneShortReplyInTheMiddleLeavesNoGap) {
    const std::uint64_t size = 5 * MiB;
    ScriptedProvider    provider(size);
    int                 started = 0;
    provider.on_request = [&](const Call& c) {
        return c.started && ++started == 2 ? Short(12345) : Reply{};
    };
    Stream stream(provider, size);
    ASSERT_TRUE(stream);
    ASSERT_TRUE(ReadToEnd(stream.operator->(), 256 * 1024, size));
    EXPECT_GE(started, 2);
    ExpectPolite(provider);
}

TEST(VirtualFileStreamReplies, OversizedReplyIsClipped) {
    const std::uint64_t size = 3 * MiB;
    ScriptedProvider    provider(size);
    provider.on_request = [](const Call&) { return Reply{S_OK, 0, true}; };
    Stream stream(provider, size);
    ASSERT_TRUE(stream);
    ASSERT_TRUE(ReadToEnd(stream.operator->(), 200000, size));
    EXPECT_GT(provider.Started(), 0u);
    ExpectPolite(provider);
}

TEST(VirtualFileStreamReplies, BadPrefetchIsRetriedOnceDirectly) {
    // The third started request goes wrong; the paste must not notice.
    const std::uint64_t size = 12 * MiB;
    for (const Reply& bad : {Fail(E_FAIL), Fail(E_OUTOFMEMORY), Short(0)}) {
        for (const std::uint32_t cb : {65536u, 1024u * 1024, 4u * 1024 * 1024}) {
            SCOPED_TRACE(::testing::Message() << "hr=" << bad.hr << " read=" << cb);
            ScriptedProvider provider(size);
            int              started   = 0;
            std::uint64_t    failed_at = 0;
            provider.on_request = [&](const Call& c) -> Reply {
                if (!c.started || ++started != 3) return Reply{};
                failed_at = c.offset;
                return bad;
            };
            Stream stream(provider, size);
            ASSERT_TRUE(stream);
            ASSERT_TRUE(ReadToEnd(stream.operator->(), cb, size));
            ASSERT_GE(started, 3);
            EXPECT_EQ(provider.FetchedAt(failed_at), 1u) << "retry at " << failed_at;
            ExpectPolite(provider);
        }
    }
}

TEST(VirtualFileStreamReplies, FailingRetryIsAnErrorNotTheEnd) {
    const std::uint64_t size = 4 * MiB;
    const std::uint64_t bad  = 64 * KiB + 512 * KiB;  // start of the third block
    for (const Reply& reply : {Fail(E_FAIL), Short(0)}) {
        for (const std::uint32_t cb : {65536u, 1024u * 1024}) {
            SCOPED_TRACE(::testing::Message() << "hr=" << reply.hr << " read=" << cb);
            ScriptedProvider provider(size);
            bool             broken = true;
            provider.on_request = [&](const Call& c) {
                const bool hit = c.offset <= bad && bad < c.offset + c.size;
                if (!broken || !hit) return Reply{};
                return c.offset == bad ? reply : Short(bad - c.offset);
            };
            Stream stream(provider, size);
            ASSERT_TRUE(stream);
            std::uint64_t pos = 0;
            ASSERT_TRUE(ReadGood(stream.operator->(), 65536, size, pos));
            // Everything in front of the bad range arrives, then an error.
            while (pos < bad) ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos));
            ASSERT_EQ(pos, bad);
            for (int i = 0; i < 2; ++i) {
                const ReadResult r = Read(stream.operator->(), cb);
                EXPECT_TRUE(FAILED(r.hr)) << "hr=" << r.hr;
                EXPECT_EQ(r.got, 0u);
                EXPECT_EQ(Position(stream.operator->()), bad);
            }
            // The consumer may retry once the peer recovers.
            broken = false;
            EXPECT_TRUE(ReadToEnd(stream.operator->(), cb, size, bad));
            ExpectPolite(provider);
        }
    }
}

// ─── Cancellation ─────────────────────────────────────────────────────────

TEST(VirtualFileStreamCancel, PropagatesFromAPrefetchWithoutAdvancing) {
    const std::uint64_t size = 8 * MiB;
    for (const HRESULT hr : {STG_E_REVERTED, E_ABORT}) {
        // 1 MiB reads hit the cancelled block first; 3 MiB reads have already
        // copied bytes from the blocks before it.
        for (const std::uint32_t cb : {1024u * 1024, 3u * 1024 * 1024}) {
            SCOPED_TRACE(::testing::Message() << "hr=" << hr << " read=" << cb);
            ScriptedProvider provider(size);
            int              started = 0;
            provider.on_request = [&](const Call& c) {
                return c.started && ++started >= 3 ? Fail(hr) : Reply{};
            };
            Stream stream(provider, size);
            ASSERT_TRUE(stream);
            std::uint64_t pos = 0;
            ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
            if (cb == 1024 * 1024) {
                ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos));
                ASSERT_TRUE(ReadGood(stream.operator->(), cb, size, pos));
            }
            const std::size_t fetched = provider.Fetched();
            const ReadResult  r       = Read(stream.operator->(), cb);
            EXPECT_EQ(r.hr, hr);
            EXPECT_EQ(r.got, 0u);
            EXPECT_EQ(Position(stream.operator->()), pos);
            EXPECT_EQ(provider.Fetched(), fetched) << "a cancelled read was retried";
            stream.Release();
            EXPECT_EQ(provider.outstanding(), 0u);
        }
    }
}

TEST(VirtualFileStreamCancel, PropagatesFromADirectFetchWithoutAdvancing) {
    const std::uint64_t size = 2 * MiB;
    for (const HRESULT hr : {STG_E_REVERTED, E_ABORT, E_FAIL}) {
        SCOPED_TRACE(::testing::Message() << "hr=" << hr);
        ScriptedProvider provider(size);
        provider.on_request = [hr](const Call&) { return Fail(hr); };
        Stream stream(provider, size);
        ASSERT_TRUE(stream);
        const ReadResult r = Read(stream.operator->(), 4096);
        EXPECT_EQ(r.hr, hr);
        EXPECT_EQ(r.got, 0u);
        EXPECT_EQ(Position(stream.operator->()), 0u);
        EXPECT_EQ(provider.calls.size(), 1u);
    }
}

// After a cancelled read the consumer still holds the stream and may read
// again. Failing again is fine; crashing or returning wrong bytes is not.

TEST(VirtualFileStreamCancel, ReadAgainInsideTheCancelledBlock) {
    const std::uint64_t size = 8 * MiB;
    ScriptedProvider    provider(size);
    bool                cancelled = false;
    provider.on_request = [&](const Call&) { return cancelled ? Fail(STG_E_REVERTED) : Reply{}; };
    Stream stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 65536, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 65536, size, pos));

    const std::uint64_t inside = 320 * KiB + 100;  // second block, not at its start
    SeekTo(stream.operator->(), inside);
    cancelled = true;
    ASSERT_EQ(Read(stream.operator->(), 4096).hr, STG_E_REVERTED);
    cancelled = false;

    const ReadResult again = Read(stream.operator->(), 4096);
    if (SUCCEEDED(again.hr)) {
        EXPECT_GT(again.got, 0u);
        EXPECT_EQ(again.data, Source(inside, again.got));
    } else {
        EXPECT_EQ(again.got, 0u);
    }
}

TEST(VirtualFileStreamCancel, ReadOnAfterAMultiBlockReadWasCancelled) {
    // The cancelled read had used up its first block, so reading on goes
    // through a direct fetch that need not end on a block boundary.
    const std::uint64_t size = 8 * MiB;
    ScriptedProvider    provider(size);
    int                 started = 0;
    provider.on_request = [&](const Call& c) {
        return c.started && ++started == 2 ? Fail(E_ABORT) : Reply{};
    };
    Stream stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    ASSERT_EQ(Read(stream.operator->(), 2 * 1024 * 1024).hr, E_ABORT);
    for (int i = 0; i < 8; ++i) {
        const ReadResult r = Read(stream.operator->(), 700000);
        if (FAILED(r.hr)) break;
        ASSERT_GT(r.got, 0u);
        ASSERT_EQ(r.data, Source(pos, r.got)) << "at " << pos;
        pos += r.got;
    }
}

// ─── Lifetime, re-entry, other readers ────────────────────────────────────

TEST(VirtualFileStreamLifetime, ReleaseAbandonsWhatIsInFlight) {
    const std::uint64_t size = 16 * MiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 1024 * 1024, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 1024 * 1024, size, pos));
    ASSERT_EQ(provider.outstanding(), 4u);
    EXPECT_EQ(provider.abandoned, 0u);
    stream.Release();
    EXPECT_EQ(provider.abandoned, 4u);
    EXPECT_EQ(provider.outstanding(), 0u);
}

TEST(VirtualFileStreamLifetime, ReentrantReadIsRefusedAndHarmless) {
    // Waiting pumps messages, which can deliver a second Read to the stream.
    const std::uint64_t size = 3 * MiB;
    ScriptedProvider    provider(size);
    Stream              stream(provider, size);
    ASSERT_TRUE(stream);
    int nested = 0;
    provider.during_wait = [&]() {
        const ReadResult r = Read(stream.operator->(), 4096);
        EXPECT_EQ(r.hr, STG_E_INUSE);
        EXPECT_EQ(r.got, 0u);
        ++nested;
    };
    EXPECT_TRUE(ReadToEnd(stream.operator->(), 100000, size));
    EXPECT_GT(nested, 0);
    ExpectPolite(provider);
}

// ─── Providers without StartChunk ─────────────────────────────────────────

TEST(VirtualFileStreamFallback, StartChunkMayFailAtAnyPoint) {
    const std::uint64_t size = 9 * MiB + 1;
    for (int working = 0; working <= 7; ++working) {
        for (const std::uint32_t cb : {65536u, 1024u * 1024}) {
            SCOPED_TRACE(::testing::Message() << "working=" << working << " read=" << cb);
            ScriptedProvider provider(size);
            int              left = working;
            provider.can_start = [&left](const Call&) { return left-- > 0; };
            Stream stream(provider, size);
            ASSERT_TRUE(stream);
            ASSERT_TRUE(ReadToEnd(stream.operator->(), cb, size));
            EXPECT_EQ(provider.Started(), static_cast<std::size_t>(working));
            EXPECT_EQ(provider.BytesRequested(), size);
            ExpectPolite(provider);
        }
    }
}

namespace {

// Overrides only what ChunkProvider requires.
class FetchOnlyProvider final : public ChunkProvider {
public:
    HRESULT FetchChunk(const std::string&, const std::string&, std::uint64_t offset,
                       std::uint32_t size, Bytes& out, bool&) override {
        out = Source(offset, size);
        return S_OK;
    }
};

}  // namespace

TEST(VirtualFileStreamFallback, BaseClassStartChunkIsUnsupported) {
    FetchOnlyProvider provider;
    EXPECT_EQ(provider.StartChunk("tx", "f0", 0, 4096), nullptr);
    Stream stream(provider, 2 * MiB);
    ASSERT_TRUE(stream);
    EXPECT_TRUE(ReadToEnd(stream.operator->(), 65536, 2 * MiB));
}

// ─── With the real provider ───────────────────────────────────────────────

TEST(VirtualFileStreamWithDispatcher, RepliesInReverseOrderAreReassembled) {
    // Hold requests back until four are pending or the file is covered, then
    // answer the newest first.
    const std::uint64_t size = 9 * MiB + 321;
    std::unique_ptr<DispatcherChunkProvider>   provider;
    std::vector<codec::ParsedFileChunkRequest> held;
    std::size_t                                max_pending = 0;
    provider = std::make_unique<DispatcherChunkProvider>(
        [&](const Bytes& frame) {
            codec::ParsedHelperMessage    outer;
            codec::ParsedFileChunkRequest req;
            if (!codec::ParseHelperMessage(frame, outer) ||
                !codec::ParseFileChunkRequest(outer.file_chunk_request_ptr,
                                              outer.file_chunk_request_len, req)) {
                ADD_FAILURE() << "bad request frame";
                return false;
            }
            held.push_back(req);
            max_pending = std::max(max_pending, provider->PendingCount());
            const bool first = req.offset == 0;
            const bool last  = req.offset + req.size == size;
            if (!first && !last && held.size() < 4) return true;
            for (auto it = held.rbegin(); it != held.rend(); ++it) {
                provider->DeliverChunk(it->transfer_id, it->file_id, it->offset,
                                       Source(it->offset, it->size),
                                       it->offset + it->size == size, "");
            }
            held.clear();
            return true;
        },
        /*timeout_ms=*/2000);
    Stream stream(*provider, size);
    ASSERT_TRUE(stream);
    EXPECT_TRUE(ReadToEnd(stream.operator->(), 512 * 1024, size));
    EXPECT_EQ(max_pending, 4u);
    EXPECT_EQ(provider->PendingCount(), 0u);
}

TEST(VirtualFileStreamWithDispatcher, ReleaseLeavesNothingPending) {
    const std::uint64_t size = 16 * MiB;
    std::unique_ptr<DispatcherChunkProvider> provider;
    provider = std::make_unique<DispatcherChunkProvider>(
        [&](const Bytes& frame) {
            codec::ParsedHelperMessage    outer;
            codec::ParsedFileChunkRequest req;
            if (!codec::ParseHelperMessage(frame, outer) ||
                !codec::ParseFileChunkRequest(outer.file_chunk_request_ptr,
                                              outer.file_chunk_request_len, req)) {
                return false;
            }
            // Answer only what the two reads below need.
            if (req.offset <= 4096) {
                provider->DeliverChunk(req.transfer_id, req.file_id, req.offset,
                                       Source(req.offset, req.size), false, "");
            }
            return true;
        },
        /*timeout_ms=*/2000);
    Stream stream(*provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    ASSERT_TRUE(ReadGood(stream.operator->(), 4096, size, pos));
    ASSERT_GT(provider->PendingCount(), 0u);
    stream.Release();
    EXPECT_EQ(provider->PendingCount(), 0u);
}

TEST(VirtualFileStreamWithDispatcher, CloneReadsWhileTheOriginalHasRequestsInFlight) {
    // The clone starts exactly where the original has a request in flight.
    // leviathan answers a second request for that offset with an error; that
    // none is sent is the provider's promise, so this needs the real one.
    const std::uint64_t size = 8 * MiB;
    std::unique_ptr<DispatcherChunkProvider>             provider;
    std::map<std::uint64_t, codec::ParsedFileChunkRequest> held;
    std::size_t                                          duplicates = 0;
    bool                                                 hold       = false;
    std::atomic<std::size_t>                             held_count{0};
    const auto deliver = [&](const codec::ParsedFileChunkRequest& req) {
        provider->DeliverChunk(req.transfer_id, req.file_id, req.offset,
                               Source(req.offset, req.size), req.offset + req.size == size, "");
    };
    provider = std::make_unique<DispatcherChunkProvider>(
        [&](const Bytes& frame) {
            codec::ParsedHelperMessage    outer;
            codec::ParsedFileChunkRequest req;
            if (!codec::ParseHelperMessage(frame, outer) ||
                !codec::ParseFileChunkRequest(outer.file_chunk_request_ptr,
                                              outer.file_chunk_request_len, req)) {
                return false;
            }
            if (held.count(req.offset) != 0) {
                ++duplicates;
                provider->DeliverChunk(req.transfer_id, req.file_id, req.offset, {}, true,
                                       "duplicate request");
            } else if (hold) {
                held.emplace(req.offset, req);
                ++held_count;
            } else {
                deliver(req);
            }
            return true;
        },
        /*timeout_ms=*/2000);
    Stream stream(*provider, size);
    ASSERT_TRUE(stream);
    std::uint64_t pos = 0;
    ASSERT_TRUE(ReadGood(stream.operator->(), 64 * 1024, size, pos));
    // The second read is answered; what it reads ahead stays in flight.
    std::thread answer_first([&]() {
        while (held_count.load() < 4) std::this_thread::yield();
        deliver(held.at(64 * KiB));
    });
    hold = true;
    ASSERT_TRUE(ReadGood(stream.operator->(), 64 * 1024, size, pos));
    answer_first.join();
    held.erase(64 * KiB);
    ASSERT_GE(held.size(), 3u);

    IStream* raw = nullptr;
    ASSERT_EQ(stream->Clone(&raw), S_OK);
    Stream clone(raw);
    const std::uint64_t in_flight = held.begin()->first;
    SeekTo(clone.operator->(), in_flight);
    std::thread answer_rest([&]() {
        // One more waiter than requests held: the clone has joined.
        const std::size_t joined = held.size() + 1;
        while (provider->PendingCount() < joined) std::this_thread::yield();
        for (const auto& [_, req] : held) deliver(req);
    });
    std::uint64_t clone_pos = in_flight;
    EXPECT_TRUE(ReadGood(clone.operator->(), 256 * 1024, size, clone_pos));
    answer_rest.join();
    held.clear();
    hold = false;
    EXPECT_TRUE(ReadToEnd(clone.operator->(), 1024 * 1024, size, clone_pos));
    EXPECT_TRUE(ReadToEnd(stream.operator->(), 1024 * 1024, size, pos));
    EXPECT_EQ(duplicates, 0u);
}
