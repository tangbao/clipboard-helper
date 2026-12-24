// Dispatcher tests for local file copies (issue #13): the files callback
// turns into one CLIPBOARD_CHANGED(FILES) frame and FILE_CHUNK_REQUEST is
// served from the last reported set only. Frames pushed by the Dispatcher
// are observed through a real SocketServer + client (frame_pipe.h).

#include "dispatch.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QByteArray>
#include <QCryptographicHash>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_manager.h"
#include "frame_pipe.h"
#include "proto_wire.h"
#include "test_lite.h"
#include "wire_decode.h"

namespace ch = leviathan::clipboard_helper;
namespace wt = wiretest;

namespace {

// Minimal manager: only the callbacks matter here.
class FilesMock : public ch::ClipboardManager {
public:
    void SetClipboardText(const std::string&) override {}
    void SetClipboardImage(const std::vector<std::uint8_t>&) override {}
    void AnnounceDelayedText(const std::string&) override {}
    void AnnounceDelayedImage(const std::string&) override {}
    void AnnounceDelayedFiles(const std::string&) override {}
    void ProvideData(const std::string&, const std::vector<std::uint8_t>&) override {}
    std::optional<std::string> GetClipboardText() override { return std::nullopt; }
    void SetOnClipboardChanged(std::function<void(const std::string&)> cb) override {
        text_cb = std::move(cb);
    }
    void SetOnFilesChanged(std::function<void(const std::vector<std::string>&)> cb) override {
        files_cb = std::move(cb);
    }
    void SetOnDataRequest(std::function<void(const std::string&)>) override {}

    std::function<void(const std::string&)>              text_cb;
    std::function<void(const std::vector<std::string>&)> files_cb;
};

// Temp directory removed on destruction (shallow: files + empty subdirs).
class TempDir {
public:
    TempDir() {
        char tmpl[] = "/tmp/ch-files-test-XXXXXX";
        const char* p = ::mkdtemp(tmpl);
        path_ = p != nullptr ? p : "";
    }
    ~TempDir() {
        if (path_.empty()) return;
        for (const auto& f : files_) ::unlink(f.c_str());
        for (const auto& d : dirs_) ::rmdir(d.c_str());
        ::rmdir(path_.c_str());
    }
    const std::string& path() const { return path_; }

    std::string WriteFile(const std::string& name, const std::string& content) {
        const std::string p = path_ + "/" + name;
        FILE* f = std::fopen(p.c_str(), "wb");
        if (f != nullptr) {
            if (!content.empty()) std::fwrite(content.data(), 1, content.size(), f);
            std::fclose(f);
        }
        files_.push_back(p);
        return p;
    }
    std::string MakeDir(const std::string& name) {
        const std::string p = path_ + "/" + name;
        ::mkdir(p.c_str(), 0700);
        dirs_.push_back(p);
        return p;
    }

private:
    std::string              path_;
    std::vector<std::string> files_, dirs_;
};

std::string Pattern(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 31 + 7) & 0xFF);
    return s;
}

std::string Sha256Hex(const std::string& s) {
    return QCryptographicHash::hash(QByteArray(s.data(), static_cast<qsizetype>(s.size())),
                                    QCryptographicHash::Sha256)
        .toHex()
        .toStdString();
}

// Give a file a modification time no other call here uses. Two writes within
// one kernel tick would otherwise leave the same one.
void Touch(const std::string& path) {
    static long    n = 0;
    const timespec t{1'000'000'000 + ++n, 0};
    const timespec times[2] = {t, t};
    ::utimensat(AT_FDCWD, path.c_str(), times, 0);
}

// Makes opening `path` fail with ELOOP, also for root, until Restore().
void Block(const std::string& path, const std::string& away) {
    EXPECT_EQ(::rename(path.c_str(), away.c_str()), 0);
    EXPECT_EQ(::symlink(path.c_str(), path.c_str()), 0);
}
void Restore(const std::string& path, const std::string& away) {
    EXPECT_EQ(::unlink(path.c_str()), 0);
    EXPECT_EQ(::rename(away.c_str(), path.c_str()), 0);
}

bool IsSourceChanged(const wt::Frame& f) {
    // The token is spelled out: it is part of the wire contract.
    return f.type == wt::kChunkData && f.error.rfind("SOURCE_CHANGED", 0) == 0 &&
           f.data.empty() && f.is_last;
}

// Everything a test needs: pipe + mock + dispatcher attached.
struct Rig {
    pipetest::FramePipe pipe;
    FilesMock           mock;
    std::chrono::steady_clock::time_point now{std::chrono::hours(1)};
    ch::Dispatcher      disp;
    bool                started{false};

    Rig() : disp(&mock, pipe.server(), [] {}, [this] { return now; }) {
        started = pipe.Start([this](const std::vector<std::uint8_t>& f) { return disp.Handle(f); });
        disp.Attach();
    }

    wt::Frame NextFrame(int timeout_ms = 2000) {
        std::vector<std::uint8_t> raw;
        if (!pipe.ReadFrame(raw, timeout_ms)) return {};
        return wt::Decode(raw);
    }

    // Reports `paths` as a new local copy.
    bool Copy(const std::vector<std::string>& paths) {
        mock.files_cb(paths);
        return NextFrame().ok;
    }

    wt::Frame Chunk(const std::string& tid, const std::string& fid, std::uint64_t off,
                    std::uint32_t size) {
        return wt::Decode(disp.Handle(wt::ChunkRequest(tid, fid, off, size)));
    }
};

}  // namespace

// ─── CLIPBOARD_CHANGED(FILES) ────────────────────────────────────────────

TEST(DispatcherFiles, ReportsFilesFrameWithMetadataAndHash) {
    TempDir td;
    const auto a   = td.WriteFile("a.txt", "hello");
    const auto dir = td.MakeDir("sub");
    const auto b   = td.WriteFile("b.bin", Pattern(1000));
    const auto e   = td.WriteFile("empty", "");

    Rig rig;
    ASSERT_TRUE(rig.started);
    ASSERT_TRUE(static_cast<bool>(rig.mock.files_cb));
    rig.mock.files_cb({a, dir, b, e});

    const auto f = rig.NextFrame();
    ASSERT_TRUE(f.ok);
    EXPECT_EQ(f.type, wt::kChanged);
    EXPECT_EQ(f.content_type, wt::kFiles);
    EXPECT_EQ(f.payload, std::string());
    ASSERT_EQ(f.files.size(), static_cast<std::size_t>(4));

    EXPECT_EQ(f.files[0].file_id, std::string("0"));
    EXPECT_EQ(f.files[0].filename, std::string("a.txt"));
    EXPECT_EQ(f.files[0].relative_path, a);
    EXPECT_EQ(f.files[0].file_size, static_cast<std::uint64_t>(5));
    EXPECT_FALSE(f.files[0].is_directory);

    EXPECT_EQ(f.files[1].file_id, std::string("1"));
    EXPECT_EQ(f.files[1].filename, std::string("sub"));
    EXPECT_EQ(f.files[1].relative_path, dir);
    EXPECT_TRUE(f.files[1].is_directory);

    EXPECT_EQ(f.files[2].file_id, std::string("2"));
    EXPECT_EQ(f.files[2].filename, std::string("b.bin"));
    EXPECT_EQ(f.files[2].file_size, static_cast<std::uint64_t>(1000));
    EXPECT_FALSE(f.files[2].is_directory);

    EXPECT_EQ(f.files[3].file_id, std::string("3"));
    EXPECT_EQ(f.files[3].filename, std::string("empty"));
    EXPECT_EQ(f.files[3].file_size, static_cast<std::uint64_t>(0));

    // content_hash: lowercase hex SHA-256 of kept absolute paths joined by "\n".
    const std::string expect = Sha256Hex(a + "\n" + dir + "\n" + b + "\n" + e);
    EXPECT_EQ(f.content_hash, expect);
    EXPECT_EQ(f.content_hash.size(), static_cast<std::size_t>(64));

    // Exactly one frame.
    EXPECT_TRUE(rig.pipe.NoFrameWithin(150));
}

TEST(DispatcherFiles, SingleFileHashIsHashOfPathAlone) {
    TempDir td;
    const auto a = td.WriteFile("only", "x");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    const auto f = rig.NextFrame();
    ASSERT_TRUE(f.ok);
    EXPECT_EQ(f.content_hash, Sha256Hex(a));
}

TEST(DispatcherFiles, NonexistentPathsDroppedIdsStayDense) {
    TempDir td;
    const auto a    = td.WriteFile("a", "1");
    const auto b    = td.WriteFile("b", "22");
    const auto gone = td.path() + "/does-not-exist";

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({gone, a, gone + "2", b});

    const auto f = rig.NextFrame();
    ASSERT_TRUE(f.ok);
    ASSERT_EQ(f.files.size(), static_cast<std::size_t>(2));
    EXPECT_EQ(f.files[0].file_id, std::string("0"));
    EXPECT_EQ(f.files[0].relative_path, a);
    EXPECT_EQ(f.files[1].file_id, std::string("1"));
    EXPECT_EQ(f.files[1].relative_path, b);
    EXPECT_EQ(f.content_hash, Sha256Hex(a + "\n" + b));

    // id "1" serves b (the second kept file), not the dropped slot.
    const auto c = rig.Chunk("t", "1", 0, 0);
    EXPECT_EQ(c.data, std::string("22"));
}

TEST(DispatcherFiles, AllPathsMissingSendsNothingAndKeepsPreviousMap) {
    TempDir td;
    const auto a = td.WriteFile("a", "kept-content");

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    rig.mock.files_cb({td.path() + "/nope1", td.path() + "/nope2"});
    EXPECT_TRUE(rig.pipe.NoFrameWithin(200));

    // The previously reported set is still served.
    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_EQ(c.error, std::string());
    EXPECT_EQ(c.data, std::string("kept-content"));
}

TEST(DispatcherFiles, NewFilesReportReplacesMap) {
    TempDir td;
    const auto a = td.WriteFile("a", "AAA");
    const auto b = td.WriteFile("b", "BBBBBB");
    const auto c = td.WriteFile("c", "CC");

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a, b});
    ASSERT_TRUE(rig.NextFrame().ok);
    rig.mock.files_cb({c});
    ASSERT_TRUE(rig.NextFrame().ok);

    EXPECT_EQ(rig.Chunk("t", "0", 0, 0).data, std::string("CC"));
    // id 1 existed in the first set only.
    const auto old = rig.Chunk("t", "1", 0, 0);
    EXPECT_NE(old.error, std::string());
    EXPECT_EQ(old.data, std::string());
}

// ─── FILE_CHUNK_REQUEST ──────────────────────────────────────────────────

TEST(DispatcherFiles, ChunkReturnsBytesAtOffsetAndIsLastAtEof) {
    TempDir td;
    const std::string content = Pattern(1000);
    const auto        a       = td.WriteFile("a.bin", content);

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto mid = rig.Chunk("tid-1", "0", 100, 300);
    EXPECT_EQ(mid.type, wt::kChunkData);
    EXPECT_EQ(mid.data, content.substr(100, 300));
    EXPECT_FALSE(mid.is_last);
    EXPECT_EQ(mid.error, std::string());
    EXPECT_EQ(mid.transfer_id, std::string("tid-1"));
    EXPECT_EQ(mid.file_id, std::string("0"));
    EXPECT_EQ(mid.offset, static_cast<std::uint64_t>(100));

    // Reaches exactly the end -> last.
    const auto exact = rig.Chunk("tid-1", "0", 700, 300);
    EXPECT_EQ(exact.data, content.substr(700, 300));
    EXPECT_TRUE(exact.is_last);

    // Asks for more than remains -> short read, last.
    const auto tail = rig.Chunk("tid-1", "0", 900, 5000);
    EXPECT_EQ(tail.data, content.substr(900));
    EXPECT_TRUE(tail.is_last);

    // One byte short of the end -> not last.
    const auto shy = rig.Chunk("tid-1", "0", 0, 999);
    EXPECT_EQ(shy.data.size(), static_cast<std::size_t>(999));
    EXPECT_FALSE(shy.is_last);
}

TEST(DispatcherFiles, ChunkSizeZeroMeans262144) {
    TempDir td;
    const std::string content = Pattern(300000);
    const auto        a       = td.WriteFile("big", content);

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.data.size(), static_cast<std::size_t>(262144));
    EXPECT_TRUE(c.data == content.substr(0, 262144));
    EXPECT_FALSE(c.is_last);

    const auto rest = rig.Chunk("t", "0", 262144, 0);
    EXPECT_EQ(rest.data.size(), static_cast<std::size_t>(300000 - 262144));
    EXPECT_TRUE(rest.is_last);
}

TEST(DispatcherFiles, ChunkSizeIsCappedAtFourMiB) {
    TempDir td;
    const std::size_t six_mib = 6u * 1024u * 1024u;
    const std::string content = Pattern(six_mib);
    const auto        a       = td.WriteFile("six", content);

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto c = rig.Chunk("t", "0", 0, 8u * 1024u * 1024u);  // asks for 8 MiB
    EXPECT_EQ(c.error, std::string());
    EXPECT_EQ(c.data.size(), static_cast<std::size_t>(4u * 1024u * 1024u));
    EXPECT_FALSE(c.is_last);
    EXPECT_TRUE(c.data == content.substr(0, 4u * 1024u * 1024u));

    // Exactly 4 MiB asked is honoured as is.
    const auto d = rig.Chunk("t", "0", 0, 4u * 1024u * 1024u);
    EXPECT_EQ(d.data.size(), static_cast<std::size_t>(4u * 1024u * 1024u));

    // A request above the cap that reaches EOF within the cap is last.
    const auto tail = rig.Chunk("t", "0", 4u * 1024u * 1024u, 0xFFFFFFFFu);
    EXPECT_EQ(tail.data.size(), six_mib - 4u * 1024u * 1024u);
    EXPECT_TRUE(tail.is_last);
}

TEST(DispatcherFiles, ChunkAtEofOffsetIsEmptyLastNoError) {
    TempDir td;
    const auto a = td.WriteFile("a", "12345");
    const auto z = td.WriteFile("z", "");

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a, z});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto c = rig.Chunk("t", "0", 5, 10);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_EQ(c.data, std::string());
    EXPECT_TRUE(c.is_last);
    EXPECT_EQ(c.error, std::string());

    // Zero-byte file: offset 0 == size.
    const auto e = rig.Chunk("t", "1", 0, 0);
    EXPECT_EQ(e.data, std::string());
    EXPECT_TRUE(e.is_last);
    EXPECT_EQ(e.error, std::string());
}

TEST(DispatcherFiles, ChunkOffsetBeyondEofIsError) {
    TempDir td;
    const auto a = td.WriteFile("a", "12345");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto c = rig.Chunk("tt", "0", 6, 10);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_NE(c.error, std::string());
    EXPECT_EQ(c.data, std::string());
    EXPECT_TRUE(c.is_last);
    EXPECT_EQ(c.transfer_id, std::string("tt"));
    EXPECT_EQ(c.file_id, std::string("0"));
    EXPECT_EQ(c.offset, static_cast<std::uint64_t>(6));
}

TEST(DispatcherFiles, ChunkUnknownFileIdIsError) {
    TempDir td;
    const auto a = td.WriteFile("a", "x");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    for (const char* id : {"1", "99", "", "abc", "-1", "0 "}) {
        const auto c = rig.Chunk("tx", id, 0, 0);
        EXPECT_EQ(c.type, wt::kChunkData);
        EXPECT_NE(c.error, std::string());
        EXPECT_EQ(c.data, std::string());
        EXPECT_TRUE(c.is_last);
        EXPECT_EQ(c.transfer_id, std::string("tx"));
        EXPECT_EQ(c.file_id, std::string(id));
    }
}

TEST(DispatcherFiles, ChunkNoFilesEverReportedIsError) {
    Rig rig;
    ASSERT_TRUE(rig.started);
    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_NE(c.error, std::string());
    EXPECT_TRUE(c.is_last);
}

TEST(DispatcherFiles, ChunkDirectoryIdIsError) {
    TempDir td;
    const auto d = td.MakeDir("dir");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({d});
    const auto reported = rig.NextFrame();
    ASSERT_TRUE(reported.ok);
    ASSERT_EQ(reported.files.size(), static_cast<std::size_t>(1));
    EXPECT_TRUE(reported.files[0].is_directory);

    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_NE(c.error, std::string());
    EXPECT_EQ(c.data, std::string());
    EXPECT_TRUE(c.is_last);
}

TEST(DispatcherFiles, ChunkFileDeletedAfterCopyIsError) {
    TempDir td;
    const auto a = td.WriteFile("a", "bye");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    ASSERT_EQ(::unlink(a.c_str()), 0);
    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_NE(c.error, std::string());
    EXPECT_EQ(c.data, std::string());
    EXPECT_TRUE(c.is_last);
}

TEST(DispatcherFiles, ChunkRequestNeverSuppliesAPath) {
    // A file_id that looks like a path must not be resolved from disk.
    TempDir td;
    const auto a = td.WriteFile("a", "x");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    const auto c = rig.Chunk("t", a, 0, 0);
    EXPECT_NE(c.error, std::string());
    EXPECT_EQ(c.data, std::string());
}

TEST(DispatcherFiles, TextChangeInvalidatesPreviouslyReportedIds) {
    TempDir td;
    const auto a = td.WriteFile("a", "data");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_EQ(rig.Chunk("t", "0", 0, 0).data, std::string("data"));

    ASSERT_TRUE(static_cast<bool>(rig.mock.text_cb));
    rig.mock.text_cb("some text");
    const auto text_frame = rig.NextFrame();
    ASSERT_TRUE(text_frame.ok);
    EXPECT_EQ(text_frame.type, wt::kChanged);
    EXPECT_EQ(text_frame.content_type, wt::kText);
    EXPECT_EQ(text_frame.payload, std::string("some text"));

    const auto c = rig.Chunk("t", "0", 0, 0);
    EXPECT_EQ(c.type, wt::kChunkData);
    EXPECT_NE(c.error, std::string());
    EXPECT_EQ(c.data, std::string());
    EXPECT_TRUE(c.is_last);
}

TEST(DispatcherFiles, FilesAfterTextServeAgain) {
    TempDir td;
    const auto a = td.WriteFile("a", "one");
    const auto b = td.WriteFile("b", "two");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    rig.mock.text_cb("t");
    ASSERT_TRUE(rig.NextFrame().ok);
    rig.mock.files_cb({b});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_EQ(rig.Chunk("t", "0", 0, 0).data, std::string("two"));
}

// ─── Chunks are read straight into the reply frame ───────────────────────

TEST(DispatcherFiles, ChunkFramesMatchReferenceBytes) {
    TempDir           td;
    const std::string content = Pattern(100000);
    const auto        a       = td.WriteFile("a", content);
    const auto        e       = td.WriteFile("empty", "");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a, e});
    ASSERT_TRUE(rig.NextFrame().ok);

    struct Case {
        const char*   id;
        std::uint64_t offset;
        std::uint32_t size;
    };
    for (const Case& c : {Case{"0", 0, 1}, Case{"0", 0, 127}, Case{"0", 1, 128},
                          Case{"0", 5, 16383}, Case{"0", 7, 16384}, Case{"0", 99999, 1},
                          Case{"0", 99999, 2}, Case{"0", 100000, 9}, Case{"0", 0, 0},
                          Case{"0", 0, 0xFFFFFFFFu}, Case{"1", 0, 0}, Case{"1", 0, 1}}) {
        const auto        raw  = rig.disp.Handle(wt::ChunkRequest("tid", c.id, c.offset, c.size));
        const std::string file = c.id[0] == '0' ? content : std::string();
        const std::string data =
            file.substr(static_cast<std::size_t>(c.offset), c.size == 0 ? 262144 : c.size);
        const auto f = wt::Decode(raw);
        ASSERT_TRUE(f.ok);
        EXPECT_NE(f.timestamp, static_cast<std::uint64_t>(0));
        EXPECT_TRUE(raw == wt::ReferenceChunk("tid", c.id, c.offset, data,
                                              c.offset + data.size() == file.size(), "",
                                              f.timestamp));
    }
}

TEST(DispatcherFiles, FileWithMultipleOfChunkSizeReassembles) {
    TempDir           td;
    const std::string content = Pattern(4 * 5000);
    const auto        a       = td.WriteFile("a", content);
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    std::string got;
    for (int i = 0; i < 4; ++i) {
        const auto c = rig.Chunk("t", "0", got.size(), 5000);
        EXPECT_EQ(c.error, std::string());
        EXPECT_EQ(c.is_last, i == 3);  // no empty extra chunk needed
        got += c.data;
    }
    EXPECT_TRUE(got == content);
}

// ─── Interruptions, resuming, changed sources ────────────────────────────

TEST(DispatcherFiles, AnyOffsetCanBeAskedForAgainInAnyOrder) {
    TempDir           td;
    const std::string content = Pattern(50000);
    const auto        a       = td.WriteFile("a", content);
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    // Never asked at 0 first: a transfer resumed on a fresh helper.
    for (const std::uint64_t off : {30000u, 10000u, 30000u, 0u, 49999u, 10000u, 50000u, 0u, 1u}) {
        const auto c = rig.Chunk("t", "0", off, 10000);
        EXPECT_EQ(c.error, std::string());
        EXPECT_TRUE(c.data == content.substr(static_cast<std::size_t>(off), 10000));
        // A failing request in between leaves nothing behind.
        EXPECT_NE(rig.Chunk("t", "0", 50001, 10).error, std::string());
        EXPECT_NE(rig.Chunk("t", "7", off, 10).error, std::string());
    }
}

TEST(DispatcherFiles, TemporaryOpenErrorFailsOnlyThatChunk) {
    TempDir           td;
    const std::string content = Pattern(9000);
    const auto        a       = td.WriteFile("a", content);
    const auto        away    = td.path() + "/away";
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_TRUE(rig.Chunk("t", "0", 0, 3000).data == content.substr(0, 3000));

    Block(a, away);
    const auto c = rig.Chunk("t", "0", 3000, 3000);
    EXPECT_NE(c.error, std::string());
    EXPECT_FALSE(IsSourceChanged(c));  // may be retried
    EXPECT_TRUE(c.is_last);

    Restore(a, away);
    EXPECT_TRUE(rig.Chunk("t", "0", 3000, 3000).data == content.substr(3000, 3000));
}

TEST(DispatcherFiles, DeletingTheFileDuringATransferCancelsIt) {
    TempDir    td;
    const auto dir = td.MakeDir("dir");
    const auto a   = td.WriteFile("a", std::string(6000, 'o'));
    const auto b   = td.WriteFile("dir/b", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a, b}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    EXPECT_EQ(rig.Chunk("t", "1", 0, 3000).error, std::string());
    ASSERT_EQ(::unlink(a.c_str()), 0);
    ASSERT_EQ(::unlink(b.c_str()), 0);
    ASSERT_EQ(::rmdir(dir.c_str()), 0);
    td.WriteFile("dir", "a file now");  // ENOTDIR
    for (const char* id : {"0", "1"}) {
        const auto c = rig.Chunk("t", id, 3000, 3000);
        EXPECT_TRUE(IsSourceChanged(c));
        EXPECT_EQ(c.error, std::string("SOURCE_CHANGED: deleted or moved"));
    }

    // Back again, with the announced size: only a new start gets it.
    td.WriteFile("a", std::string(6000, 'n'));
    Touch(a);
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'n'));
    EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).data, std::string(3000, 'n'));
}

// The answer alone settles it, without another request above offset 0.
TEST(DispatcherFiles, PasteAfterADeletedFileIsBackIsServedAtOnce) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    ASSERT_EQ(::unlink(a.c_str()), 0);
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
    td.WriteFile("a", std::string(6000, 'n'));
    Touch(a);
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'n'));
}

TEST(DispatcherFiles, StartingWithADeletedFileIsAnOrdinaryError) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    ASSERT_EQ(::unlink(a.c_str()), 0);
    const auto c = rig.Chunk("t", "0", 0, 3000);
    EXPECT_EQ(c.error.rfind("open failed", 0), std::size_t{0});
    EXPECT_FALSE(IsSourceChanged(c));
}

TEST(DispatcherFiles, CopyingTheSameFilesAgainKeepsTheTransferGoing) {
    TempDir           td;
    const std::string content = Pattern(9000);
    const auto        a       = td.WriteFile("a", content);
    const auto        b       = td.WriteFile("b", Pattern(20000));
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a, b});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_FALSE(rig.Chunk("t", "0", 0, 3000).is_last);
    rig.mock.files_cb({a, b});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_TRUE(rig.Chunk("t", "0", 3000, 3000).data == content.substr(3000, 3000));

    // Even with another clipboard in between, once they are back.
    rig.mock.text_cb("text");
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_NE(rig.Chunk("t", "0", 6000, 3000).error, std::string());
    rig.mock.files_cb({a, b});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_TRUE(rig.Chunk("t", "0", 6000, 3000).data == content.substr(6000, 3000));
}

// File ids are indexes, so another selection reuses them.
TEST(DispatcherFiles, TransferNeverContinuesWithAnotherSelection) {
    TempDir    td;
    const auto a = td.WriteFile("a", Pattern(9000));
    const auto b = td.WriteFile("b", std::string(9000, 'b'));
    for (const bool text_between : {false, true}) {
        Rig rig;
        ASSERT_TRUE(rig.started);
        rig.mock.files_cb({a});
        ASSERT_TRUE(rig.NextFrame().ok);
        EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
        if (text_between) {
            rig.mock.text_cb("text");
            ASSERT_TRUE(rig.NextFrame().ok);
        }
        rig.mock.files_cb({b});
        ASSERT_TRUE(rig.NextFrame().ok);
        EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
        // The new selection starts normally.
        EXPECT_EQ(rig.Chunk("u", "0", 0, 3000).data, std::string(3000, 'b'));
        EXPECT_EQ(rig.Chunk("u", "0", 3000, 3000).data, std::string(3000, 'b'));
    }
}

TEST(DispatcherFiles, ChangeDuringTransferCancelsIt) {
    struct Case {
        const char*                                             what;
        std::function<void(TempDir&, const std::string& path)> change;
    };
    const Case cases[] = {
        {"same-size edit in place",
         [](TempDir&, const std::string& p) {
             const int fd = ::open(p.c_str(), O_WRONLY | O_CLOEXEC);
             EXPECT_EQ(::pwrite(fd, "XX", 2, 8000), static_cast<ssize_t>(2));
             ::close(fd);
             Touch(p);
         }},
        {"replaced by rename, same size and time",
         [](TempDir& td, const std::string& p) {
             struct stat st {};
             ::stat(p.c_str(), &st);
             const auto     n        = td.WriteFile("new", std::string(9000, 'n'));
             const timespec times[2] = {st.st_mtim, st.st_mtim};
             ::utimensat(AT_FDCWD, n.c_str(), times, 0);
             EXPECT_EQ(::rename(n.c_str(), p.c_str()), 0);
         }},
        {"truncated", [](TempDir&, const std::string& p) {
             EXPECT_EQ(::truncate(p.c_str(), 5000), 0);
         }},
        {"truncated before the requested offset", [](TempDir&, const std::string& p) {
             EXPECT_EQ(::truncate(p.c_str(), 10), 0);
         }},
        {"grown", [](TempDir&, const std::string& p) {
             EXPECT_EQ(::truncate(p.c_str(), 9001), 0);
         }},
        // Opening the FIFO must not block either.
        {"replaced by a FIFO", [](TempDir&, const std::string& p) {
             ::unlink(p.c_str());
             EXPECT_EQ(::mkfifo(p.c_str(), 0600), 0);
         }},
    };
    for (const Case& c : cases) {
        std::printf("  %s\n", c.what);
        TempDir    td;
        const auto a = td.WriteFile("a", Pattern(9000));
        Rig rig;
        ASSERT_TRUE(rig.started);
        rig.mock.files_cb({a});
        ASSERT_TRUE(rig.NextFrame().ok);
        EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
        EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).error, std::string());
        c.change(td, a);
        const auto f = rig.Chunk("t", "0", 6000, 3000);
        EXPECT_TRUE(IsSourceChanged(f));
        EXPECT_EQ(f.transfer_id, std::string("t"));
        EXPECT_EQ(f.offset, static_cast<std::uint64_t>(6000));
        // Asking again, or for an earlier part, does not bring it back.
        EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 6000, 3000)));
        EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
    }
}

TEST(DispatcherFiles, EditBetweenCopyAndPasteIsServedIfTheSizeHolds) {
    TempDir    td;
    const auto a = td.WriteFile("a", Pattern(6000));
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);

    // First and second paste, each after an edit.
    for (const char fill : {'x', 'y'}) {
        td.WriteFile("a", std::string(6000, fill));
        Touch(a);
        EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, fill));
        const auto rest = rig.Chunk("t", "0", 3000, 3000);
        EXPECT_EQ(rest.data, std::string(3000, fill));
        EXPECT_TRUE(rest.is_last);
    }

    // The receiver was promised 6000 bytes.
    for (const std::size_t size : {std::size_t{5999}, std::size_t{6001}, std::size_t{0}}) {
        td.WriteFile("a", std::string(size, 'z'));
        EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    }

    // Copying it again announces the new size.
    td.WriteFile("a", "short");
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string("short"));
}

// Edited, then copied again while the first copy is still being sent.
TEST(DispatcherFiles, RecopyingAnEditedFileDoesNotRescueTheOldTransfer) {
    TempDir    td;
    const auto a = td.WriteFile("a", Pattern(6000));
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_EQ(rig.Chunk("old", "0", 0, 3000).error, std::string());
    td.WriteFile("a", std::string(6000, 'n'));
    Touch(a);
    rig.mock.files_cb({a});
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("old", "0", 3000, 3000)));
    EXPECT_EQ(rig.Chunk("new", "0", 0, 3000).data, std::string(3000, 'n'));
    EXPECT_EQ(rig.Chunk("new", "0", 3000, 3000).data, std::string(3000, 'n'));
}

// ─── Several transfers at once ───────────────────────────────────────────

namespace {

void EditInPlace(TempDir& td, const std::string& name, char fill) {
    td.WriteFile(name, std::string(6000, fill));
    Touch(td.path() + "/" + name);
}

}  // namespace

TEST(DispatcherFiles, AnotherTransferDoesNotMoveARunningOneToAnEditedFile) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t1", "0", 0, 3000).data, std::string(3000, 'o'));
    EditInPlace(td, "a", 'n');
    EXPECT_EQ(rig.Chunk("t2", "0", 0, 3000).data, std::string(3000, 'n'));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t1", "0", 3000, 3000)));
    EXPECT_EQ(rig.Chunk("t2", "0", 3000, 3000).data, std::string(3000, 'n'));
}

TEST(DispatcherFiles, AnotherTransferDoesNotMoveARunningOneToAnotherFile) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'a'));
    const auto b = td.WriteFile("b", std::string(6000, 'b'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t1", "0", 0, 3000).error, std::string());
    ASSERT_TRUE(rig.Copy({b}));
    EXPECT_EQ(rig.Chunk("t2", "0", 0, 3000).data, std::string(3000, 'b'));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t1", "0", 3000, 3000)));
    EXPECT_EQ(rig.Chunk("t2", "0", 3000, 3000).data, std::string(3000, 'b'));
}

// Resumed on a new helper, so nothing but the report is known about b.
TEST(DispatcherFiles, ResumingAReusedIdGoesByTheLatestReport) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'a'));
    const auto b = td.WriteFile("b", std::string(6000, 'b'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}) && rig.Copy({b}));
    EXPECT_EQ(rig.Chunk("tb", "0", 3000, 3000).data, std::string(3000, 'b'));
    // Edited since the report.
    ASSERT_TRUE(rig.Copy({b}));
    EditInPlace(td, "b", 'n');
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("tb2", "0", 3000, 3000)));
}

// Two pastes of one copy have the same transfer id.
TEST(DispatcherFiles, SecondPasteOfAnEditedFileCancelsTheRunningOne) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    // Unchanged: both pastes run.
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'o'));
    EditInPlace(td, "a", 'n');
    // Being refused at offset 0 tells the running transfer nothing.
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    // This does. Requests it had already sent are refused as well.
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 1000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 4000, 1000)));
    // Then the next paste is served at once.
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'n'));
    // It is a running transfer like any other.
    EditInPlace(td, "a", 'm');
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
}

// The transfer was told that its file is no longer the copied one.
TEST(DispatcherFiles, PasteAfterAReplacedSelectionIsServedAtOnce) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    const auto b = td.WriteFile("b", std::string(6000, 'b'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    ASSERT_TRUE(rig.Copy({b}));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
    ASSERT_TRUE(rig.Copy({a}));
    EditInPlace(td, "a", 'n');  // after the copy, so only the notice counts
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'n'));
}

TEST(DispatcherFiles, TextOnTheClipboardIsNotASourceChange) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    rig.mock.text_cb("text");
    ASSERT_TRUE(rig.NextFrame().ok);
    EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).error, std::string("unknown file_id"));
}

// Two pastes under one id must never get different versions, not even when the
// user has copied the edited file again in between.
TEST(DispatcherFiles, CopyingAgainDoesNotMoveARunningTransferToTheNewVersion) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, '1'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, '1'));  // paste 1
    EditInPlace(td, "a", '2');
    ASSERT_TRUE(rig.Copy({a}));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));     // paste 2
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));  // paste 1 goes on
    // The parent gives the new copy an id of its own.
    EXPECT_EQ(rig.Chunk("t2", "0", 0, 6000).data, std::string(6000, '2'));
}

// With several requests on their way the end can be served before the middle.
TEST(DispatcherFiles, ServingTheEndFirstDoesNotFinishATransfer) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, '1'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 2000).data, std::string(2000, '1'));
    EXPECT_TRUE(rig.Chunk("t", "0", 4000, 2000).is_last);
    EditInPlace(td, "a", '2');
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 2000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 2000, 2000)));

    // Once the middle is there too, it has finished.
    EXPECT_EQ(rig.Chunk("u", "0", 0, 2000).error, std::string());
    EXPECT_EQ(rig.Chunk("u", "0", 4000, 2000).error, std::string());
    EXPECT_EQ(rig.Chunk("u", "0", 2000, 2000).error, std::string());
    EditInPlace(td, "a", '3');
    EXPECT_EQ(rig.Chunk("u", "0", 0, 2000).data, std::string(2000, '3'));
}

// One paste got everything, but another one of the same id is still reading.
TEST(DispatcherFiles, FinishedPasteDoesNotEndAnotherOneOfTheSameId) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, '1'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    EXPECT_TRUE(rig.Chunk("t", "0", 3000, 3000).is_last);
    EditInPlace(td, "a", '2');
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));

    // The other one only shows by asking for a part that was served already.
    EXPECT_EQ(rig.Chunk("u", "0", 0, 3000).error, std::string());
    EXPECT_TRUE(rig.Chunk("u", "0", 3000, 3000).is_last);
    EXPECT_EQ(rig.Chunk("u", "0", 3000, 1000).error, std::string());
    EditInPlace(td, "a", '3');
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("u", "0", 0, 3000)));
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("u", "0", 4000, 2000)));
}

// A transfer that was dropped without a word ends after a minute.
TEST(DispatcherFiles, IdleTransferMakesWayForTheEditedFile) {
    TempDir    td;
    const auto a    = td.WriteFile("a", std::string(6000, 'o'));
    const auto away = td.path() + "/away";
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    // A request that fails for another reason still counts as activity.
    rig.now += std::chrono::seconds(30);
    Block(a, away);
    EXPECT_NE(rig.Chunk("t", "0", 3000, 3000).error, std::string());
    Restore(a, away);

    EditInPlace(td, "a", 'n');
    rig.now += std::chrono::seconds(59);
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    rig.now += std::chrono::seconds(1);  // being refused at offset 0 is no activity
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'n'));
    EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).data, std::string(3000, 'n'));
}

// The old version is back, but the running transfer has been called off.
TEST(DispatcherFiles, CancelledTransferStaysCancelled) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'o'));
    td.WriteFile("other", std::string(6000, 'n'));
    const auto swap = [&] {  // renaming keeps inode and modification time
        EXPECT_EQ(::rename(a.c_str(), (td.path() + "/tmp").c_str()), 0);
        EXPECT_EQ(::rename((td.path() + "/other").c_str(), a.c_str()), 0);
        EXPECT_EQ(::rename((td.path() + "/tmp").c_str(), (td.path() + "/other").c_str()), 0);
    };
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    swap();
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 0, 3000)));
    swap();
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("t", "0", 3000, 3000)));
    // Starting over with the version it began with is always fine.
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).data, std::string(3000, 'o'));
    EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).data, std::string(3000, 'o'));
}

// Finished transfers make room first, so many small files copied meanwhile do
// not make a big one lose its version, not even one that has been paused.
TEST(DispatcherFiles, ManyFinishedTransfersDoNotEvictARunningOne) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'a'));
    const auto b = td.WriteFile("b", std::string(6000, 'b'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("big", "0", 0, 3000).error, std::string());
    ASSERT_TRUE(rig.Copy({b}));
    for (int i = 0; i < 1000; ++i) {  // running as well: there is room for them
        EXPECT_FALSE(rig.Chunk("other" + std::to_string(i), "0", 0, 1).is_last);
    }
    rig.now += std::chrono::seconds(61);
    for (int i = 0; i < 100; ++i) {
        EXPECT_TRUE(rig.Chunk("small" + std::to_string(i), "0", 0, 0).is_last);
    }
    EXPECT_TRUE(IsSourceChanged(rig.Chunk("big", "0", 3000, 3000)));
}

TEST(DispatcherFiles, ChmodDoesNotCancelATransfer) {
    TempDir    td;
    const auto a = td.WriteFile("a", std::string(6000, 'a'));
    Rig rig;
    ASSERT_TRUE(rig.started && rig.Copy({a}));
    EXPECT_EQ(rig.Chunk("t", "0", 0, 3000).error, std::string());
    ASSERT_EQ(::chmod(a.c_str(), 0400), 0);
    EXPECT_EQ(rig.Chunk("t", "0", 3000, 3000).data, std::string(3000, 'a'));
}

// At offset 0 a new modification time is accepted before reading, so only the
// check after reading can object to one that keeps changing.
TEST(DispatcherFiles, ChangeWhileReadingAChunkIsNoticed) {
    TempDir        td;
    const auto     a = td.WriteFile("a", Pattern(4 * 1024 * 1024));
    FilesMock      mock;
    ch::Dispatcher disp(&mock, nullptr, [] {});
    disp.Attach();
    mock.files_cb({a});

    std::atomic<bool> stop{false};
    std::thread       writer([&] {
        while (!stop.load()) Touch(a);
    });
    bool noticed = false;
    for (int i = 0; i < 200 && !noticed; ++i) {
        noticed = IsSourceChanged(
            wt::Decode(disp.Handle(wt::ChunkRequest("t", "0", 0, 4 * 1024 * 1024))));
    }
    stop.store(true);
    writer.join();
    EXPECT_TRUE(noticed);
}

// sysfs attributes report a size of 4096 and then return less, without
// having changed. The frame was laid out for 4096 bytes and has to be encoded
// again.
TEST(DispatcherFiles, ShortReadIsReencodedWithTheRealLength) {
    const std::string attr = "/sys/devices/system/cpu/online";
    struct stat       st {};
    if (::stat(attr.c_str(), &st) != 0 || st.st_size == 0) {
        std::printf("  skipped: no usable %s\n", attr.c_str());
        return;
    }
    std::ifstream     in(attr);
    const std::string content(std::istreambuf_iterator<char>(in), {});
    ASSERT_TRUE(!content.empty() && content.size() < static_cast<std::size_t>(st.st_size));

    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({attr});
    ASSERT_TRUE(rig.NextFrame().ok);
    for (const std::size_t offset : {std::size_t{0}, std::size_t{1}, content.size()}) {
        const auto raw = rig.disp.Handle(wt::ChunkRequest("t", "0", offset, 0));
        const auto f   = wt::Decode(raw);
        ASSERT_TRUE(f.ok);
        EXPECT_TRUE(raw == wt::ReferenceChunk("t", "0", offset, content.substr(offset), true, "",
                                              f.timestamp));
    }
}

TEST(DispatcherFiles, ChunkRequestsDoNotLeakDescriptors) {
    TempDir    td;
    const auto a   = td.WriteFile("a", "12345");
    const auto dir = td.WriteFile("later-a-directory", "x");
    Rig rig;
    ASSERT_TRUE(rig.started);
    rig.mock.files_cb({a, dir, "/sys/devices/system/cpu/online"});
    ASSERT_TRUE(rig.NextFrame().ok);
    ASSERT_EQ(::unlink(dir.c_str()), 0);
    ASSERT_EQ(::mkdir(dir.c_str(), 0700), 0);

    const auto open_fds = [] {
        namespace fs = std::filesystem;
        return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator());
    };
    const auto before = open_fds();
    for (int i = 0; i < 50; ++i) {
        rig.Chunk("t", "0", 0, 0);   // served
        rig.Chunk("t", "0", 99, 0);  // offset beyond the end
        rig.Chunk("t", "1", 0, 0);   // not a regular file any more
        rig.Chunk("t", "1", 1, 0);   // changed
        rig.Chunk("t", "2", 0, 0);   // short read
    }
    EXPECT_EQ(open_fds(), before);
    ::rmdir(dir.c_str());
}

// The socket thread serves chunks while a backend thread reports new copies.
TEST(DispatcherFiles, ConcurrentLocalChangeNeverMixesFiles) {
    TempDir           td;
    const std::string one = std::string(300000, 'a'), two = std::string(200000, 'b');
    const auto        a = td.WriteFile("a", one);
    const auto        b = td.WriteFile("b", two);
    FilesMock      mock;
    ch::Dispatcher disp(&mock, nullptr, [] {});
    disp.Attach();
    mock.files_cb({a});

    std::atomic<bool> stop{false};
    std::thread       backend([&] {
        while (!stop.load()) {
            mock.files_cb({b});
            mock.text_cb("text");
            mock.files_cb({a});
        }
    });
    int wrong = 0;
    for (int i = 0; i < 500; ++i) {
        const auto c = wt::Decode(disp.Handle(wt::ChunkRequest("t", "0", 0, 1024 * 1024)));
        const bool ok = c.error.empty() ? (c.data == one || c.data == two) : c.data.empty();
        if (!ok || !c.is_last) ++wrong;
    }
    stop.store(true);
    backend.join();
    EXPECT_EQ(wrong, 0);
}

// ─── Other frame types ───────────────────────────────────────────────────

TEST(DispatcherFiles, FileTransferProgressHasNoReply) {
    Rig rig;
    ASSERT_TRUE(rig.started);
    leviathan::clipboard_helper::proto_wire::Writer w;
    w.WriteStringField(1, "tid");
    w.WriteUint64Field(2, 10);
    w.WriteUint64Field(3, 100);
    const auto sub   = w.take();
    const auto reply = rig.disp.Handle(wt::Envelope(wt::kProgress, 10, &sub));
    EXPECT_TRUE(reply.empty());
    // Bare progress frame (no body) too.
    EXPECT_TRUE(rig.disp.Handle(wt::Envelope(wt::kProgress)).empty());
}

TEST(DispatcherFiles, FileChunkDataToHelperIsError) {
    Rig rig;
    ASSERT_TRUE(rig.started);
    leviathan::clipboard_helper::proto_wire::Writer w;
    w.WriteStringField(1, "tid");
    w.WriteStringField(2, "0");
    const auto sub   = w.take();
    const auto reply = wt::Decode(rig.disp.Handle(wt::Envelope(wt::kChunkData, 9, &sub)));
    ASSERT_TRUE(reply.ok);
    EXPECT_EQ(reply.type, wt::kError);
    EXPECT_NE(reply.error_message, std::string());
}

TEST(DispatcherFiles, MalformedChunkRequestBodyIsError) {
    Rig rig;
    ASSERT_TRUE(rig.started);
    const std::vector<std::uint8_t> bad{0x0A, 0x7F, 'a'};
    const auto reply = wt::Decode(rig.disp.Handle(wt::Envelope(wt::kChunkRequest, 8, &bad)));
    ASSERT_TRUE(reply.ok);
    // Either an ERROR frame or a FILE_CHUNK_DATA carrying an error is a
    // refusal; success data is not.
    EXPECT_TRUE(reply.type == wt::kError ||
                (reply.type == wt::kChunkData && !reply.error.empty()));
}
