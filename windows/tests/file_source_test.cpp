// file_source_test.cpp — serving a copied file in chunks, and noticing that it
// changed on the way. Real files, but a clock of the test's own.
//
// Sizes, last-write times and contents are set explicitly: two writes can land
// in one tick of the file system's clock.

#include <windows.h>
#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "file_source.h"
#include "helper_proto.h"

using leviathan::clipboard_helper::FileIdentity;
using leviathan::clipboard_helper::FileSources;
using leviathan::clipboard_helper::StatFile;
namespace proto = leviathan::clipboard_helper::proto;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kIdleMs = 60'000;
constexpr std::uint32_t kChunk  = 100;
constexpr std::size_t   kSize   = 4 * kChunk;

Bytes Contents(std::uint32_t version, std::size_t len = kSize) {
    Bytes b(len);
    for (std::size_t i = 0; i < len; ++i) {
        b[i] = static_cast<std::uint8_t>((i * 7 + i / 256 * 13) ^ (version * 0x5Bu));
    }
    return b;
}

// Stands in for ReadFile in this program, to change a file between the open
// and the read of one request.
std::function<void()> g_before_read;
std::function<void()> g_after_read;
decltype(&::ReadFile) g_read_file = nullptr;

BOOL WINAPI HookedReadFile(HANDLE file, LPVOID buffer, DWORD size, LPDWORD got, LPOVERLAPPED at) {
    if (g_before_read) std::exchange(g_before_read, nullptr)();
    const BOOL ok = g_read_file(file, buffer, size, got, at);
    if (g_after_read) {
        const DWORD error = ::GetLastError();
        std::exchange(g_after_read, nullptr)();
        ::SetLastError(error);
    }
    return ok;
}

// Replaces the import table entry of this program, once.
bool HookReadFile() {
    if (g_read_file != nullptr) return true;
    auto*       base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
    const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir  = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto* dll = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         dll->Name != 0; ++dll) {
        const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + dll->OriginalFirstThunk);
        auto*       slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + dll->FirstThunk);
        for (; name->u1.AddressOfData != 0; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
            if (std::strcmp(import->Name, "ReadFile") != 0) continue;
            DWORD old = 0;
            if (!::VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return false;
            g_read_file = reinterpret_cast<decltype(&::ReadFile)>(slot->u1.Function);
            slot->u1.Function = reinterpret_cast<ULONGLONG>(&HookedReadFile);
            ::VirtualProtect(slot, sizeof(*slot), old, &old);
            return true;
        }
    }
    return false;
}

class FileSourceTest : public ::testing::Test {
protected:
    struct Answer {
        bool        known{false};
        std::string error;
        Bytes       data;
        bool        is_last{false};
    };

    void SetUp() override {
        wchar_t temp[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, temp);
        static int serial = 0;
        dir_ = std::wstring(L"\\\\?\\") + temp + L"lh_file_source_" +
               std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(++serial);
        ASSERT_TRUE(::CreateDirectoryW(dir_.c_str(), nullptr));
        a_ = Path(L"a");
        ASSERT_NO_FATAL_FAILURE(Write(a_, Contents(1), 1));
    }
    void TearDown() override {
        g_before_read = g_after_read = nullptr;
        for (const auto& f : files_) ::DeleteFileW(f.c_str());
        for (auto it = dirs_.rbegin(); it != dirs_.rend(); ++it) ::RemoveDirectoryW(it->c_str());
        EXPECT_TRUE(::RemoveDirectoryW(dir_.c_str())) << "a file is still open or was left behind";
    }

    std::wstring Path(const std::wstring& name) {
        files_.push_back(dir_ + L"\\" + name);
        return files_.back();
    }
    // In place: the file keeps its index.
    static void Write(const std::wstring& path, const Bytes& data, std::uint32_t mtime) {
        HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_ALWAYS, 0, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE) << ::GetLastError();
        DWORD wrote = 0;
        EXPECT_TRUE(data.empty() || ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr));
        EXPECT_TRUE(::SetEndOfFile(h));
        SetTime(h, mtime);
        ::CloseHandle(h);
    }
    static void SetTime(HANDLE h, std::uint32_t mtime) {
        ULARGE_INTEGER t{};
        t.QuadPart = 133'000'000'000'000'000ull + mtime;   // `mtime` in 100 ns
        const FILETIME ft{t.LowPart, t.HighPart};
        EXPECT_TRUE(::SetFileTime(h, nullptr, nullptr, &ft));
    }
    // Another file at the same path, as an editor that saves through a
    // temporary file leaves it.
    void Replace(const std::wstring& path, const Bytes& data, std::uint32_t mtime) {
        const std::wstring temp = path + L".new";
        ASSERT_NO_FATAL_FAILURE(Write(temp, data, mtime));
        ASSERT_TRUE(::MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
    }

    void Report(const std::vector<std::wstring>& paths) {
        std::vector<FileIdentity> versions;
        for (const auto& p : paths) versions.push_back(StatFile(p));
        sources_.Report(paths, versions);
    }
    Answer Ask(const std::string& id, std::uint64_t offset, std::uint32_t want = kChunk,
               const std::string& file = "0") {
        FileSources::Chunk c;
        Answer a;
        a.known = sources_.Read(id, file, offset, want, c);
        if (!a.known) return a;
        a.error   = c.error;
        a.is_last = c.is_last;
        if (c.size > 0) a.data.assign(c.data, c.data + c.size);
        if (!a.error.empty()) EXPECT_TRUE(a.data.empty()) << "bytes together with an error";
        return a;
    }
    static ::testing::AssertionResult Changed(const Answer& a) {
        if (a.known && a.error.find(proto::kSourceChangedToken) != std::string::npos) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << (a.known ? "answer \"" + a.error + "\" with " + std::to_string(a.data.size()) + " bytes"
                           : "unknown file");
    }
    // An error of its own, which must not read as a change.
    static ::testing::AssertionResult Refused(const Answer& a, const char* text) {
        if (a.known && a.error.find(text) != std::string::npos && !Changed(a)) return ::testing::AssertionSuccess();
        return ::testing::AssertionFailure()
               << (a.known ? "answer \"" + a.error + "\" with " + std::to_string(a.data.size()) + " bytes"
                           : "unknown file");
    }
    static ::testing::AssertionResult Serves(const Answer& a, const Bytes& whole, std::uint64_t offset,
                                             std::uint32_t want = kChunk) {
        if (!a.known) return ::testing::AssertionFailure() << "unknown file";
        if (!a.error.empty()) return ::testing::AssertionFailure() << a.error;
        const std::size_t from = static_cast<std::size_t>(std::min<std::uint64_t>(offset, whole.size()));
        const std::size_t to   = std::min<std::size_t>(from + want, whole.size());
        if (a.data != Bytes(whole.begin() + static_cast<std::ptrdiff_t>(from),
                            whole.begin() + static_cast<std::ptrdiff_t>(to))) {
            return ::testing::AssertionFailure() << "wrong bytes, " << a.data.size() << " of them";
        }
        return ::testing::AssertionSuccess();
    }
    ::testing::AssertionResult ServesAll(const std::string& id, const Bytes& whole, const std::string& file = "0") {
        for (std::uint64_t at = 0; at < whole.size(); at += kChunk) {
            const auto r = Serves(Ask(id, at, kChunk, file), whole, at);
            if (!r) return ::testing::AssertionFailure() << "at " << at << ": " << r.message();
        }
        return ::testing::AssertionSuccess();
    }

    std::uint64_t             now_{5'000'000};
    FileSources               sources_{kIdleMs, [this] { return now_; }};
    std::wstring              dir_, a_;
    std::vector<std::wstring> dirs_;

private:
    std::vector<std::wstring> files_;
};

}  // namespace

// ─── Which file a request means ──────────────────────────────────────────

TEST_F(FileSourceTest, ATransferKeepsItsFileAfterSomethingElseIsCopied) {
    const auto b = Path(L"b");
    Write(b, Contents(2), 1);
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    Report({b});
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    sources_.Clear();
    EXPECT_TRUE(Serves(Ask("t", 2 * kChunk), Contents(1), 2 * kChunk));
    // Also when it is begun again.
    EXPECT_TRUE(ServesAll("t", Contents(1)));
}

TEST_F(FileSourceTest, AFileNotBegunYetComesFromTheCopyTheTransferBeganWith) {
    std::vector<std::wstring> one, two;
    for (std::uint32_t i = 0; i < 3; ++i) {
        one.push_back(Path(L"one" + std::to_wstring(i)));
        two.push_back(Path(L"two" + std::to_wstring(i)));
        Write(one[i], Contents(10 + i), 1);
        Write(two[i], Contents(20 + i), 1);
    }
    Report(one);
    ASSERT_TRUE(Serves(Ask("t", 0, kChunk, "0"), Contents(10), 0));
    Report(two);
    EXPECT_TRUE(ServesAll("t", Contents(11), "1"));
    EXPECT_TRUE(ServesAll("u", Contents(21), "1"));
    // A copy that cannot be asked for by path leaves both as they are.
    sources_.Clear();
    EXPECT_TRUE(ServesAll("t", Contents(11), "1"));
    EXPECT_TRUE(ServesAll("t", Contents(12), "2"));
    EXPECT_FALSE(Ask("v", 0, kChunk, "1").known);
}

TEST_F(FileSourceTest, TheCopiesOfTheLastEightTransfersAreRemembered) {
    std::vector<std::vector<std::wstring>> copies;
    for (std::uint32_t i = 0; i < 8; ++i) {
        copies.push_back({Path(L"x" + std::to_wstring(i)), Path(L"y" + std::to_wstring(i))});
        Write(copies[i][0], Contents(30 + i), 1);
        Write(copies[i][1], Contents(50 + i), 1);
        Report(copies[i]);
        ASSERT_TRUE(Serves(Ask("t" + std::to_string(i), 0), Contents(30 + i), 0));
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        EXPECT_TRUE(ServesAll("t" + std::to_string(i), Contents(50 + i), "1")) << i;
    }
}

TEST_F(FileSourceTest, AnUnknownFileIsNotReportedAsChanged) {
    EXPECT_FALSE(Ask("t", 0).known) << "nothing was copied yet";
    Report({a_});
    for (const char* id : {"1", "", "x", "-1", "0x", " 0", "99999999999999999999", "18446744073709551616"}) {
        for (const std::uint64_t offset : {0u, kChunk}) EXPECT_FALSE(Ask("t", offset, kChunk, id).known) << id;
    }
    // With many files a character that is no digit must not count as one.
    Report(std::vector<std::wstring>(100, a_));
    EXPECT_TRUE(Ask("u", 0, kChunk, "99").known);
    for (const char* id : {":", "x", "1:", "100"}) EXPECT_FALSE(Ask("u", 0, kChunk, id).known) << id;
}

// ─── Later chunks ─────────────────────────────────────────────────────────

TEST_F(FileSourceTest, ALaterChunkOfAChangedFileIsRefusedForGood) {
    const std::vector<std::pair<const char*, std::function<void()>>> changes = {
        {"same size, other time", [&] { Write(a_, Contents(2), 2); }},
        {"other time only", [&] { Write(a_, Contents(1), 2); }},
        {"other file, same size and time", [&] { Replace(a_, Contents(2), 1); }},
        {"grown, same time", [&] { Write(a_, Contents(1, kSize + 1), 1); }},
        {"truncated, same time", [&] { Write(a_, Contents(1, kSize - 1), 1); }},
        {"truncated before the offset", [&] { Write(a_, Contents(1, 10), 1); }},
        {"emptied", [&] { Write(a_, {}, 1); }},
        {"deleted", [&] { ASSERT_TRUE(::DeleteFileW(a_.c_str())); }},
    };
    int n = 0;
    for (const auto& [what, change] : changes) {
        SCOPED_TRACE(what);
        Write(a_, Contents(1), 1);
        Report({a_});
        const std::string id = "t" + std::to_string(++n);
        ASSERT_TRUE(Serves(Ask(id, 0), Contents(1), 0));
        ASSERT_TRUE(Serves(Ask(id, kChunk), Contents(1), kChunk));
        change();
        EXPECT_TRUE(Changed(Ask(id, 2 * kChunk)));
        // Requests that were on their way, and even after the file is as it was.
        EXPECT_TRUE(Changed(Ask(id, 3 * kChunk)));
        Write(a_, Contents(1), 1);
        EXPECT_TRUE(Changed(Ask(id, kChunk)));
        EXPECT_TRUE(Changed(Ask(id, kSize)));
        EXPECT_TRUE(Changed(Ask(id, kSize + 1000)));
    }
}

TEST_F(FileSourceTest, WithoutARecordALaterChunkIsCheckedAgainstTheReport) {
    Report({a_});
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    // The report does not say which file it was, but the first chunk did.
    Replace(a_, Contents(2), 1);
    EXPECT_TRUE(Changed(Ask("t", 2 * kChunk)));
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(Changed(Ask("u", kChunk)));
    Write(a_, Contents(1), 1);
    EXPECT_TRUE(Changed(Ask("u", 2 * kChunk)));
}

TEST_F(FileSourceTest, AMovedFolderCountsAsDeleted) {
    dirs_.push_back(dir_ + L"\\sub");
    ASSERT_TRUE(::CreateDirectoryW(dirs_[0].c_str(), nullptr));
    const auto inner = Path(L"sub\\f"), moved = Path(L"moved\\f");
    Write(inner, Contents(1), 1);
    Report({inner});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    // Possible at all only if no handle is kept between chunks.
    ASSERT_TRUE(::MoveFileW(dirs_[0].c_str(), (dir_ + L"\\moved").c_str()));
    dirs_[0] = dir_ + L"\\moved";
    EXPECT_TRUE(Changed(Ask("t", kChunk)));
}

TEST_F(FileSourceTest, AFileThatCannotBeOpenedForAMomentIsNotAChange) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    HANDLE exclusive = ::CreateFileW(a_.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(exclusive, INVALID_HANDLE_VALUE);
    for (const std::uint64_t offset : {0u, kChunk}) {
        const Answer a = Ask("t", offset);
        EXPECT_TRUE(a.known);
        EXPECT_FALSE(a.error.empty());
        EXPECT_FALSE(Changed(a));
    }
    ::CloseHandle(exclusive);
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
}

TEST_F(FileSourceTest, AChangeBetweenOpenAndReadIsNoticed) {
    ASSERT_TRUE(HookReadFile());
    const auto edit     = [&] { Write(a_, Contents(2), 2); };
    const auto truncate = [&] { Write(a_, Contents(1, kChunk + 5), 1); };
    int n = 0;
    for (const std::uint64_t offset : {0u, kChunk}) {
        for (int kind = 0; kind < 3; ++kind) {
            if (offset == 0 && kind == 1) continue;   // still has all of the first chunk
            SCOPED_TRACE(::testing::Message() << "offset " << offset << " kind " << kind);
            Write(a_, Contents(1), 1);
            Report({a_});
            const std::string id = "t" + std::to_string(++n);
            if (offset > 0) ASSERT_TRUE(Serves(Ask(id, 0), Contents(1), 0));
            if (kind == 0) g_before_read = edit;
            if (kind == 1) g_before_read = truncate;
            if (kind == 2) g_after_read  = edit;
            EXPECT_TRUE(Changed(Ask(id, offset)));
            EXPECT_FALSE(g_before_read || g_after_read) << "ReadFile was not called";
            EXPECT_TRUE(Changed(Ask(id, 2 * kChunk)));
        }
    }
}

// ─── Offset 0: a paste begins ─────────────────────────────────────────────

TEST_F(FileSourceTest, AnUnchangedFileCanAlwaysBeBegunAgain) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    EXPECT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    EXPECT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    EXPECT_TRUE(ServesAll("t", Contents(1)));
    EXPECT_TRUE(ServesAll("t", Contents(1)));
    Report({a_});
    EXPECT_TRUE(ServesAll("t", Contents(1)));
    now_ += 10 * kIdleMs;
    EXPECT_TRUE(ServesAll("t", Contents(1)));
}

TEST_F(FileSourceTest, AFileEditedBeforeThePasteNeedsOnlyTheReportedSize) {
    Report({a_});
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(ServesAll("t", Contents(2)));
    for (const std::size_t size : {kSize - 1, kSize + 1, std::size_t{0}}) {
        Write(a_, Contents(3, size), 3);
        EXPECT_TRUE(Changed(Ask("u" + std::to_string(size), 0))) << size;
    }
}

TEST_F(FileSourceTest, AChangedFileCannotBeBegunWhileItIsBeingRead) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    ASSERT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    Write(a_, Contents(2), 2);
    // Being refused is not what the running paste has to be told.
    for (int i = 0; i < 3; ++i) EXPECT_TRUE(Changed(Ask("t", 0)));
    EXPECT_TRUE(Changed(Ask("t", 2 * kChunk)));
    // Now it knows.
    EXPECT_TRUE(ServesAll("t", Contents(2)));
}

TEST_F(FileSourceTest, RequestsOnTheirWayStayRefusedUntilTheNewStart) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    Write(a_, Contents(2), 2);
    Report({a_});   // the same paths again, so what is there now is what was reported
    EXPECT_TRUE(Changed(Ask("t", kChunk)));
    EXPECT_TRUE(Changed(Ask("t", 2 * kChunk)));
    EXPECT_TRUE(Changed(Ask("t", 3 * kChunk)));
    EXPECT_TRUE(ServesAll("t", Contents(2)));
}

TEST_F(FileSourceTest, ANewVersionMayBeginOnceTheOnlyPasteHasEverything) {
    Report({a_});
    ASSERT_TRUE(ServesAll("t", Contents(1)));
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(ServesAll("t", Contents(2)));
    // The new version is then guarded like the first.
    Write(a_, Contents(3), 3);
    EXPECT_TRUE(ServesAll("t", Contents(3)));
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(3), 0));
    Write(a_, Contents(4), 4);
    EXPECT_TRUE(Changed(Ask("t", 0)));
}

TEST_F(FileSourceTest, WithTwoPastesOneThatHasEverythingIsNotEnough) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    ASSERT_TRUE(ServesAll("t", Contents(1)));
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(Changed(Ask("t", 0)));
    // The slower paste has its next chunk refused, not taken from the new one.
    EXPECT_TRUE(Changed(Ask("t", kChunk)));
}

TEST_F(FileSourceTest, TheLastChunkAloneDoesNotFinishATransfer) {
    Report({a_});
    int n = 0;
    // Every order of the four chunks, stopped before the last of them.
    std::vector<std::uint32_t> order = {0, 1, 2, 3};
    do {
        SCOPED_TRACE(::testing::Message() << order[0] << order[1] << order[2] << order[3]);
        Write(a_, Contents(1), 1);
        const std::string id = "t" + std::to_string(++n);
        for (int i = 0; i < 3; ++i) ASSERT_TRUE(Serves(Ask(id, order[i] * kChunk), Contents(1), order[i] * kChunk));
        Write(a_, Contents(2), 2);
        EXPECT_TRUE(Changed(Ask(id, 0)));
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(FileSourceTest, ChunksInAnyOrderFinishATransfer) {
    Report({a_});
    int n = 0;
    // Also with the start later than others: that is still one paste.
    std::vector<std::uint32_t> order = {0, 1, 2, 3};
    do {
        SCOPED_TRACE(::testing::Message() << order[0] << order[1] << order[2] << order[3]);
        Write(a_, Contents(1), 1);
        const std::string id = "t" + std::to_string(++n);
        ASSERT_TRUE(Serves(Ask(id, 150, 30), Contents(1), 150, 30));   // overlaps others
        for (const std::uint32_t i : order) {
            ASSERT_TRUE(Serves(Ask(id, i * kChunk), Contents(1), i * kChunk));
        }
        Write(a_, Contents(2), 2);
        EXPECT_TRUE(ServesAll(id, Contents(2)));
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(FileSourceTest, ANewVersionMayBeginOnceTheTransferIsIdle) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    now_ += kIdleMs - 1;
    ASSERT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));   // still alive
    Write(a_, Contents(2), 2);
    now_ += kIdleMs - 1;
    EXPECT_TRUE(Changed(Ask("t", 0)));
    // Asking in vain does not keep it alive.
    now_ += 1;
    EXPECT_TRUE(ServesAll("t", Contents(2)));
}

TEST_F(FileSourceTest, CopyingAnEditedFileAgainDoesNotReplaceTheVersionBeingRead) {
    // Same size and another one; the running paste would not notice the first.
    for (const std::size_t size : {kSize, kSize + 50}) {
        SCOPED_TRACE(size);
        const std::string id = "t" + std::to_string(size);
        Write(a_, Contents(1), 1);
        Report({a_});
        ASSERT_TRUE(Serves(Ask(id, 0), Contents(1), 0));
        Write(a_, Contents(2, size), 2);
        Report({a_});
        EXPECT_TRUE(Changed(Ask(id, 0)));
        EXPECT_TRUE(Changed(Ask(id, 0)));
        EXPECT_TRUE(Changed(Ask(id, kChunk))) << "chunks of two versions in one paste";
        EXPECT_TRUE(ServesAll(id, Contents(2, size)));
    }
}

TEST_F(FileSourceTest, AChunkAskedAgainAfterTheEndCountsAsAnotherReader) {
    Report({a_});
    for (const std::uint32_t again : {kChunk, 2 * kChunk}) {
        SCOPED_TRACE(again);
        const std::string id = "t" + std::to_string(again);
        Write(a_, Contents(1), 1);
        ASSERT_TRUE(ServesAll(id, Contents(1)));
        ASSERT_TRUE(Serves(Ask(id, again), Contents(1), again));
        Write(a_, Contents(2), 2);
        EXPECT_TRUE(Changed(Ask(id, 0)));
        EXPECT_TRUE(Changed(Ask(id, 2 * kChunk)));
        EXPECT_TRUE(ServesAll(id, Contents(2)));
    }
}

TEST_F(FileSourceTest, TheFinalChunkAskedAgainIsStillTheSameReader) {
    // Its reply was lost; nobody else begins with the end of a file.
    Report({a_});
    ASSERT_TRUE(ServesAll("t", Contents(1)));
    for (int i = 0; i < 2; ++i) ASSERT_TRUE(Serves(Ask("t", 3 * kChunk), Contents(1), 3 * kChunk));
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(ServesAll("t", Contents(2)));
}

TEST_F(FileSourceTest, WhichOrdersOfChunksEndAPaste) {
    const std::size_t size = 2 * kChunk + 50;
    struct Case { std::vector<std::uint32_t> chunks; bool over; };
    int n = 0;
    for (const Case& c : {Case{{1, 0, 2}, true}, Case{{0, 1, 2, 2}, true}, Case{{0, 1, 2, 3}, true},   // 3: at the end, 4: behind it
                          Case{{0, 1, 2, 4}, true},
                          Case{{0, 1, 2, 1}, false}, Case{{0, 1, 2, 2, 1}, false},
                          Case{{0, 0, 1, 2}, false}, Case{{1, 0, 0, 2}, false}}) {
        std::string order;
        for (const std::uint32_t i : c.chunks) order += std::to_string(i);
        SCOPED_TRACE(order);
        const std::string id = "t" + std::to_string(++n);
        Write(a_, Contents(1, size), 1);
        Report({a_});
        for (const std::uint32_t i : c.chunks) {
            const std::uint64_t at = i >= 3 ? size + (i - 3) : i * kChunk;
            ASSERT_TRUE(Serves(Ask(id, at), Contents(1, size), at));
        }
        Write(a_, Contents(2, size), 2);
        Report({a_});
        if (c.over) {
            EXPECT_TRUE(ServesAll(id, Contents(2, size)));
        } else {
            EXPECT_TRUE(Changed(Ask(id, 0)));
        }
    }
}

TEST_F(FileSourceTest, FilesOfTheSameNamesElsewhereDoNotTakeOverARunningTransfer) {
    // Older peers derive the id from the names alone.
    dirs_ = {dir_ + L"\\1", dir_ + L"\\2"};
    for (const auto& d : dirs_) ASSERT_TRUE(::CreateDirectoryW(d.c_str(), nullptr));
    const std::vector<std::wstring> one = {Path(L"1\\f"), Path(L"1\\g")}, two = {Path(L"2\\f"), Path(L"2\\g")};
    // Equal in all but the contents and the files themselves.
    for (std::uint32_t i = 0; i < 2; ++i) {
        Write(one[i], Contents(10 + i), 1);
        Write(two[i], Contents(20 + i), 1);
    }
    Report(one);
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(10), 0));
    Report(two);
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(10), kChunk));
    EXPECT_TRUE(ServesAll("t", Contents(10))) << "begun again";
    EXPECT_TRUE(ServesAll("t", Contents(11), "1")) << "a file not begun before";
    EXPECT_TRUE(ServesAll("u", Contents(20)));
    EXPECT_TRUE(ServesAll("u", Contents(21), "1"));
    // Only one of the paths is another one.
    Report({one[0], two[1]});
    EXPECT_TRUE(ServesAll("t", Contents(11), "1"));
    // The order of the files is part of what file_id means.
    Report({one[1], one[0]});
    EXPECT_TRUE(ServesAll("t", Contents(10)));
}

TEST_F(FileSourceTest, ANewReportOfAnotherVersionDoesNotHelp) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    Report({a_});
    Write(a_, Contents(2), 2);   // edited after it was copied again
    EXPECT_TRUE(Changed(Ask("t", 0)));
}

TEST_F(FileSourceTest, ANewVersionOfAnotherSizeNeedsANewReport) {
    Report({a_});
    ASSERT_TRUE(ServesAll("t", Contents(1)));
    Write(a_, Contents(2, kSize + 1), 2);
    EXPECT_TRUE(Changed(Ask("t", 0)));
    now_ += kIdleMs;
    EXPECT_TRUE(Changed(Ask("t", 0)));
    Report({a_});
    EXPECT_TRUE(ServesAll("t", Contents(2, kSize + 1)));
}

TEST_F(FileSourceTest, FilesOfOneTransferAreIndependent) {
    const auto b = Path(L"b");
    Write(b, Contents(2), 1);
    Report({a_, b});
    ASSERT_TRUE(Serves(Ask("t", 0, kChunk, "0"), Contents(1), 0));
    ASSERT_TRUE(Serves(Ask("t", 0, kChunk, "1"), Contents(2), 0));
    Write(a_, Contents(3), 3);
    EXPECT_TRUE(Changed(Ask("t", kChunk, kChunk, "0")));
    EXPECT_TRUE(ServesAll("t", Contents(2), "1"));
}

// ─── Files without a path, and copies that were dropped ──────────────────

namespace {
constexpr const char* kNotLocal = "no longer on the clipboard";
constexpr const char* kDropped  = "this copy is no longer known";
}  // namespace

TEST_F(FileSourceTest, NoLocalFileAnswersForATransferOfFilesWithoutAPath) {
    sources_.Clear({L"mail.txt"});
    // Not served here; the caller has them.
    EXPECT_FALSE(Ask("v", 0).known);
    EXPECT_FALSE(Ask("v", kChunk).known);
    Report({a_});
    EXPECT_TRUE(Refused(Ask("v", 0), kNotLocal));
    EXPECT_TRUE(Refused(Ask("v", kChunk), kNotLocal));
    EXPECT_TRUE(ServesAll("t", Contents(1)));
    sources_.Clear({L"other.txt"});
    EXPECT_TRUE(Refused(Ask("v", 0), kNotLocal));
    EXPECT_TRUE(ServesAll("t", Contents(1))) << "a local copy stays readable";
    // On the clipboard again.
    sources_.Clear({L"mail.txt"});
    EXPECT_FALSE(Ask("v", 0).known);
}

TEST_F(FileSourceTest, FilesWithoutAPathAreToldApartByAllThatIsKnownOfThem) {
    sources_.Clear({L"ab|1", L"c|2"});
    EXPECT_FALSE(Ask("v", 0).known);
    for (const std::vector<std::wstring>& other :
         {std::vector<std::wstring>{L"ab|1", L"c|3"}, {L"ab|1"}, {L"c|2", L"ab|1"}, {L"ab|1c", L"|2"}, {}}) {
        sources_.Clear(other);
        EXPECT_TRUE(Refused(Ask("v", 0), kNotLocal)) << other.size();
    }
    sources_.Clear({L"ab|1", L"c|2"});
    EXPECT_FALSE(Ask("v", 0).known);
}

TEST_F(FileSourceTest, TheSameNamesWithAndWithoutAPathAreNotTheSameCopy) {
    sources_.Clear({L"a"});
    EXPECT_FALSE(Ask("v", 0).known);
    Report({a_});
    EXPECT_TRUE(Refused(Ask("v", 0), kNotLocal));
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    sources_.Clear({L"a"});
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    EXPECT_TRUE(ServesAll("t", Contents(1)));
}

TEST_F(FileSourceTest, ADroppedCopyIsRefusedUntilItIsReportedAgain) {
    std::vector<std::vector<std::wstring>> copies;
    for (std::uint32_t i = 0; i < 9; ++i) {
        copies.push_back({Path(L"x" + std::to_wstring(i)), Path(L"y" + std::to_wstring(i))});
        Write(copies[i][0], Contents(30 + i), 1);
        Write(copies[i][1], Contents(50 + i), 1);
        Report(copies[i]);
        ASSERT_TRUE(Serves(Ask("t" + std::to_string(i), 0), Contents(30 + i), 0));
    }
    // The current copy has a file 1 of the same size: it must not stand in.
    EXPECT_TRUE(Refused(Ask("t0", 0, kChunk, "1"), kDropped));
    EXPECT_TRUE(Refused(Ask("t0", kChunk, kChunk, "1"), kDropped));
    // A file it began with goes on, and can be begun again.
    EXPECT_TRUE(Serves(Ask("t0", kChunk), Contents(30), kChunk));
    EXPECT_TRUE(ServesAll("t0", Contents(30)));
    Report({a_});
    EXPECT_TRUE(Refused(Ask("t0", 0, kChunk, "1"), kDropped));
    // The same names in another folder are another copy.
    dirs_.push_back(dir_ + L"\\other");
    ASSERT_TRUE(::CreateDirectoryW(dirs_[0].c_str(), nullptr));
    const std::vector<std::wstring> namesakes = {Path(L"other\\x0"), Path(L"other\\y0")};
    for (const auto& path : namesakes) Write(path, Contents(99), 1);
    Report(namesakes);
    EXPECT_TRUE(Refused(Ask("t0", 0, kChunk, "1"), kDropped));
    Report(copies[0]);
    EXPECT_TRUE(ServesAll("t0", Contents(50), "1"));
}

TEST_F(FileSourceTest, TheLast1024TransfersAreKnown) {
    sources_.Clear({L"mail.txt"});
    EXPECT_FALSE(Ask("v", 0).known);
    Report({a_});
    for (int i = 0; i < 1023; ++i) ASSERT_TRUE(Serves(Ask("n" + std::to_string(i), 0), Contents(1), 0));
    EXPECT_TRUE(Refused(Ask("v", 0), kNotLocal));
    // That was a use of it, so 1024 others are needed to push it out.
    for (int i = 0; i < 1024; ++i) ASSERT_TRUE(Serves(Ask("m" + std::to_string(i), 0), Contents(1), 0));
    EXPECT_TRUE(Serves(Ask("v", 0), Contents(1), 0)) << "the list grows without bound";
}

// ─── The limit on records ─────────────────────────────────────────────────
//
// Whether a running transfer still has its record shows once the file has
// changed: with one the changed file cannot be begun, without one it can.

namespace {
constexpr int kMaxRecords = 1024;
std::string Id(int i) { return "r" + std::to_string(i); }
}  // namespace

TEST_F(FileSourceTest, TheRecordUnusedForLongestIsDroppedFirst) {
    Report({a_});
    for (int i = 0; i < kMaxRecords; ++i) ASSERT_TRUE(Serves(Ask(Id(i), 0), Contents(1), 0));
    ASSERT_TRUE(Serves(Ask(Id(0), kChunk), Contents(1), kChunk));   // 1 is the oldest now
    ASSERT_TRUE(Serves(Ask("more", 0), Contents(1), 0));
    Write(a_, Contents(2), 2);
    for (const int kept : {0, 2, 3, kMaxRecords / 2, kMaxRecords - 1}) EXPECT_TRUE(Changed(Ask(Id(kept), 0))) << kept;
    EXPECT_TRUE(Changed(Ask("more", 0)));
    EXPECT_TRUE(Serves(Ask(Id(1), 0), Contents(2), 0));
}

TEST_F(FileSourceTest, FinishedRecordsAreDroppedBeforeRunningOnes) {
    const auto b = Path(L"b");
    Write(b, Contents(5), 1);
    Report({a_, b});
    for (int i = 0; i < kMaxRecords; ++i) {
        const bool other = i == 700;
        ASSERT_TRUE(Serves(Ask(Id(i), 0, kChunk, other ? "1" : "0"), Contents(other ? 5 : 1), 0));
        if (i == 600) {   // served completely
            for (std::uint32_t at = kChunk; at < kSize; at += kChunk) ASSERT_TRUE(Serves(Ask(Id(i), at), Contents(1), at));
        }
    }
    Write(b, Contents(6), 6);
    ASSERT_TRUE(Changed(Ask(Id(700), kChunk, kChunk, "1")));   // told of a change
    ASSERT_TRUE(Serves(Ask("more", 0), Contents(1), 0));
    ASSERT_TRUE(Serves(Ask("again", 0), Contents(1), 0));
    Write(a_, Contents(2), 2);
    for (const int kept : {0, 1, 2, 599, 601}) EXPECT_TRUE(Changed(Ask(Id(kept), 0))) << kept;
}

TEST_F(FileSourceTest, ATransferGoesOnWithoutItsRecord) {
    Report({a_});
    ASSERT_TRUE(Serves(Ask("t", 0), Contents(1), 0));
    for (int i = 0; i < kMaxRecords; ++i) ASSERT_TRUE(Serves(Ask(Id(i), 0), Contents(1), 0));
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(1), kChunk));
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(Changed(Ask("t", 2 * kChunk)));
}

// ─── Boundaries ───────────────────────────────────────────────────────────

TEST_F(FileSourceTest, AnEmptyFileIsServedAsTheEnd) {
    Write(a_, {}, 1);
    Report({a_});
    for (const std::uint64_t offset : {0u, 1u, 5000u}) {
        const Answer a = Ask("t", offset);
        EXPECT_TRUE(Serves(a, {}, 0));
        EXPECT_TRUE(a.is_last);
    }
}

TEST_F(FileSourceTest, TheEndIsMarkedByAShortChunk) {
    Report({a_});
    struct Case { std::uint64_t offset; std::uint32_t want; std::size_t got; bool last; };
    for (const Case c : {Case{0, kChunk, kChunk, false}, Case{kSize - 10, kChunk, 10, true},
                         // Not known to be the last, as in the macOS helper.
                         Case{kSize - kChunk, kChunk, kChunk, false},
                         Case{0, kSize + 1, kSize, true}, Case{kSize - 1, kChunk, 1, true},
                         Case{kSize, kChunk, 0, true}, Case{kSize + 1, kChunk, 0, true},
                         Case{UINT64_MAX, kChunk, 0, true}, Case{UINT64_MAX - 5, UINT32_MAX, 0, true}}) {
        SCOPED_TRACE(::testing::Message() << c.offset << " + " << c.want);
        const Answer a = Ask("t", c.offset, c.want);
        EXPECT_TRUE(Serves(a, Contents(1), c.offset, c.want));
        EXPECT_EQ(a.data.size(), c.got);
        EXPECT_EQ(a.is_last, c.last);
    }
}

TEST_F(FileSourceTest, ARequestForNothingServesNothingAndIsNoProgress) {
    Report({a_});
    EXPECT_TRUE(Serves(Ask("t", 0, 0), Contents(1), 0, 0));
    EXPECT_TRUE(Serves(Ask("t", kChunk, 0), Contents(1), kChunk, 0));
    // No byte of the first version went out, so none can be mixed with these.
    Write(a_, Contents(2), 2);
    EXPECT_TRUE(Serves(Ask("t", 0), Contents(2), 0));
}

TEST_F(FileSourceTest, AChangeDuringTheFirstReadDoesNotHoldUpTheNextPaste) {
    Report({a_});
    ASSERT_TRUE(HookReadFile());
    g_before_read = [this] { Write(a_, Contents(2), 2); };
    EXPECT_TRUE(Changed(Ask("t", 0)));
    EXPECT_TRUE(Serves(Ask("t", 0), Contents(2), 0));
    EXPECT_TRUE(Serves(Ask("t", kChunk), Contents(2), kChunk));
}

TEST_F(FileSourceTest, LargeRequestsAreServedWhole) {
    constexpr std::uint32_t MiB = 1024 * 1024;
    const Bytes whole = Contents(1, 5 * MiB + 3);
    Write(a_, whole, 1);
    Report({a_});
    // The buffer is given back after a large request and taken again.
    for (const std::uint32_t want : {MiB, MiB + 1, 4 * MiB, 100u, 4 * MiB, MiB}) {
        for (const std::uint64_t offset : {std::uint64_t{0}, std::uint64_t{2 * MiB + 1}, std::uint64_t{5 * MiB}}) {
            EXPECT_TRUE(Serves(Ask("t", offset, want), whole, offset, want)) << want << " at " << offset;
        }
    }
}

TEST_F(FileSourceTest, OffsetsBeyondFourGigabytesAreRight) {
    constexpr std::uint64_t kFar = (5ull << 30) + 123;
    HANDLE h = ::CreateFileW(a_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, 0, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    DWORD n = 0;
    if (!::DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &n, nullptr)) {
        ::CloseHandle(h);
        GTEST_SKIP() << "no sparse files here";
    }
    const Bytes tail = Contents(7, kChunk);
    LARGE_INTEGER to{};
    to.QuadPart = static_cast<LONGLONG>(kFar);
    EXPECT_TRUE(::SetFilePointerEx(h, to, nullptr, FILE_BEGIN));
    EXPECT_TRUE(::WriteFile(h, tail.data(), kChunk, &n, nullptr));
    SetTime(h, 1);
    ::CloseHandle(h);
    Report({a_});
    EXPECT_TRUE(Serves(Ask("t", 0), Bytes(kChunk), 0));
    const Answer a = Ask("t", kFar, 2 * kChunk);
    EXPECT_TRUE(a.error.empty()) << a.error;
    EXPECT_TRUE(a.data == tail);
    EXPECT_TRUE(a.is_last);
}

TEST_F(FileSourceTest, LongAndNonAsciiPathsWork) {
    std::wstring sub;
    for (int i = 0; i < 3; ++i) {
        sub += std::wstring(120, L'd') + L"\\";
        dirs_.push_back(dir_ + L"\\" + sub.substr(0, sub.size() - 1));
        ASSERT_TRUE(::CreateDirectoryW(dirs_.back().c_str(), nullptr));
    }
    const std::vector<std::wstring> paths = {Path(sub + L"f.bin"),
                                             Path(L"\u6587\u4ef6 \u00fc \u0416 \U0001F600.bin")};
    ASSERT_GT(paths[0].size(), 360u);
    for (std::uint32_t i = 0; i < 2; ++i) Write(paths[i], Contents(40 + i), 1);
    Report(paths);
    for (std::uint32_t i = 0; i < 2; ++i) {
        const std::string file = std::to_string(i);
        EXPECT_TRUE(ServesAll("t", Contents(40 + i), file));
        ASSERT_TRUE(::DeleteFileW(paths[i].c_str()));
        EXPECT_TRUE(Changed(Ask("t", kChunk, kChunk, file)));
    }
}

TEST_F(FileSourceTest, StatFileMatchesWhatIsRead) {
    const FileIdentity id = StatFile(a_);
    EXPECT_EQ(id.size, kSize);
    EXPECT_NE(id.last_write, 0u);
    EXPECT_FALSE(id.has_index);
    const FileIdentity none = StatFile(a_ + L"-missing");
    EXPECT_EQ(none.size, 0u);
    EXPECT_EQ(none.last_write, 0u);
}
