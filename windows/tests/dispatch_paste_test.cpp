// dispatch_paste_test.cpp — which clipboard events end a paste that is still
// running, tested with the real dispatcher, STA thread, pipe and OLE clipboard.
//
// The program never runs on the desktop it is started from: main() creates a
// private window station, which has its own clipboard, and runs the tests in a
// child process there. The user's clipboard is neither read nor changed.

#include <windows.h>
#include <ole2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_ops.h"
#include "dispatch.h"
#include "dispatch_codec.h"
#include "helper_proto.h"
#include "pipe_server.h"
#include "proto_wire.h"
#include "sta_worker.h"
#include "virtual_file_provider.h"

using namespace leviathan::clipboard_helper;
using proto::ClipboardContentType;
using proto::HelperMessageType;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kReadSize = 64 * 1024;
constexpr std::uint32_t kFileSize = 6 * kReadSize;
// Far below the 30 s a request may take: a paste that ends later was not
// cancelled, it timed out.
constexpr ULONGLONG     kPromptMs = 10'000;

Bytes Contents(const std::string& transfer_id, std::uint64_t offset, std::size_t len) {
    const std::uint64_t seed = std::hash<std::string>{}(transfer_id) | 1;
    Bytes b(len);
    for (std::size_t i = 0; i < len; ++i) {
        b[i] = static_cast<std::uint8_t>(((offset + i) / 8 + 1) * seed >> (8 * ((offset + i) % 8)));
    }
    return b;
}

// Contents of file 1 of a transfer are those of another transfer's file 0.
std::string ContentsId(const std::string& transfer_id, const std::string& file_id) {
    return file_id == "0" ? transfer_id : transfer_id + "/" + file_id;
}

Bytes Announcement(ClipboardContentType type, const std::string& id, int files = 1) {
    proto_wire::Writer ann;
    ann.WriteEnumField(proto::kAnnFieldContentType, static_cast<int>(type));
    ann.WriteStringField(proto::kAnnFieldContentHash, id);
    if (type == ClipboardContentType::Files) {
        for (int i = 0; i < files; ++i) {
            proto_wire::Writer meta;
            meta.WriteStringField(dispatch_codec::kFMFieldFileId, std::to_string(i));
            meta.WriteStringField(dispatch_codec::kFMFieldFilename, "a" + std::to_string(i) + ".bin");
            meta.WriteUint64Field(dispatch_codec::kFMFieldFileSize, kFileSize);
            ann.WriteSubMessageField(proto::kAnnFieldFiles, meta.bytes());
        }
        ann.WriteStringField(proto::kAnnFieldTransferId, id);
    }
    proto_wire::Writer w;
    w.WriteEnumField(proto::kFieldType, static_cast<int>(HelperMessageType::AnnounceDelayed));
    w.WriteSubMessageField(proto::kFieldAnnouncement, ann.bytes());
    return w.take();
}

Bytes SetText(const char* text) {
    proto_wire::Writer data;
    data.WriteEnumField(proto::kCDFieldContentType, static_cast<int>(ClipboardContentType::Text));
    data.WriteBytesField(proto::kCDFieldPayload, reinterpret_cast<const std::uint8_t*>(text),
                         std::strlen(text));
    proto_wire::Writer w;
    w.WriteEnumField(proto::kFieldType, static_cast<int>(HelperMessageType::SetClipboard));
    w.WriteSubMessageField(proto::kFieldClipboardData, data.bytes());
    return w.take();
}

// Waits while dispatching messages: this thread owns clipboard contents at
// times, and is told of their loss by a message somebody waits on.
bool PumpUntil(HANDLE event, DWORD timeout_ms) {
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    for (;;) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) return false;
        const DWORD r = ::MsgWaitForMultipleObjects(1, &event, FALSE,
                                                    static_cast<DWORD>(deadline - now), QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) return true;
        if (r != WAIT_OBJECT_0 + 1) return false;
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) ::DispatchMessageW(&msg);
    }
}

// Another program with a file that has no path on the clipboard.
class MailProgram {
public:
    MailProgram(const std::string& contents_id, std::uint64_t size) : provider_(contents_id) {
        thread_ = std::thread([this, size] {
            const bool ole = SUCCEEDED(::OleInitialize(nullptr));
            VirtualFileSpec spec;
            spec.file_id  = "0";
            spec.name     = L"mail.txt";
            spec.size     = size;
            IDataObject* object = nullptr;
            HRESULT hr = CreateVirtualClipboardDataObject({spec}, "mail", &provider_, &object);
            for (int i = 0; i < 1000 && SUCCEEDED(hr); ++i) {
                hr = ::OleSetClipboard(object);
                if (hr != CLIPBRD_E_CANT_OPEN) break;
                hr = S_OK;
                ::Sleep(5);
            }
            ready_.set_value(hr);
            PumpUntil(leave_, INFINITE - 1);
            if (object != nullptr) {
                if (::OleIsCurrentClipboard(object) == S_OK) ::OleSetClipboard(nullptr);
                object->Release();
            }
            if (ole) ::OleUninitialize();
        });
    }
    ~MailProgram() {
        ::SetEvent(leave_);
        thread_.join();
        ::CloseHandle(leave_);
    }
    HRESULT Copied() { return ready_.get_future().get(); }

private:
    struct Provider final : ChunkProvider {
        explicit Provider(std::string contents_id) : id(std::move(contents_id)) {}
        HRESULT FetchChunk(const std::string&, const std::string&, std::uint64_t offset, std::uint32_t size,
                           Bytes& out, bool& is_last) override {
            out     = Contents(id, offset, size);
            is_last = false;
            return S_OK;
        }
        std::string id;
    };
    Provider              provider_;
    HANDLE                leave_{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::promise<HRESULT> ready_;
    std::thread           thread_;
};

// The helper without its process, and the parent at the other end of the pipe.
class PasteTest : public ::testing::Test {
protected:
    // Runs on the reader thread for every chunk request; false leaves the
    // request unanswered.
    std::function<bool(const dispatch_codec::ParsedFileChunkRequest&)> on_request_;

    void SetUp() override {
        ASSERT_TRUE(sta_.Start());
        name_ = L"\\\\.\\pipe\\lh-dispatch-test-" +
            std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(++serial_);
        server_ = std::make_unique<PipeServer>(name_, [this](const Bytes& r) { return dispatcher_->Handle(r); });
        dispatcher_ = std::make_unique<Dispatcher>(&sta_, server_.get());
        server_->SetOnConnect([this] { return dispatcher_->OnConnect(); });
        sta_.SetOnClipboardChanged([this] { dispatcher_->OnClipboardChanged(); });
        sta_.SetOnRenderFormat([this](unsigned int f, bool c) { dispatcher_->OnRenderFormat(f, c); });
        serve_ = std::thread([this] { server_->Run(); });

        fence_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Connect();
        ASSERT_NE(pipe_, INVALID_HANDLE_VALUE);
    }

    void Connect() {
        const ULONGLONG deadline = ::GetTickCount64() + 10'000;
        while (pipe_ == INVALID_HANDLE_VALUE && ::GetTickCount64() < deadline) {
            pipe_ = ::CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (pipe_ == INVALID_HANDLE_VALUE) ::Sleep(1);
        }
        if (pipe_ != INVALID_HANDLE_VALUE) parent_ = std::thread([this] { ParentLoop(); });
    }
    // The parent goes away. Not from the reader thread.
    void Disconnect() {
        leaving_ = true;
        ::CancelIoEx(pipe_, nullptr);
        parent_.join();
        leaving_ = false;
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }

    void TearDown() override {
        if (stream_ != nullptr) stream_->Release();
        if (object_ != nullptr) object_->Release();
        // Same order as main.cpp.
        if (server_) server_->Stop();
        if (serve_.joinable()) serve_.join();
        leaving_ = true;
        if (pipe_ != INVALID_HANDLE_VALUE) ::CancelIoEx(pipe_, nullptr);
        if (parent_.joinable()) parent_.join();
        if (dispatcher_) dispatcher_->ReleaseStaBoundResources(&sta_);
        sta_.Stop();
        if (pipe_ != INVALID_HANDLE_VALUE) ::CloseHandle(pipe_);
        if (fence_ != nullptr) ::CloseHandle(fence_);
    }

    void Send(const Bytes& payload) {
        std::lock_guard<std::mutex> lock(write_mu_);
        std::uint32_t len = static_cast<std::uint32_t>(payload.size());
        Io(true, &len, sizeof(len));
        Io(true, const_cast<std::uint8_t*>(payload.data()), len);
    }
    // Frames are handled in order, so the ERROR for an unknown type tells that
    // everything sent before it was carried out. The STA thread may still have
    // to hear of the change; the second step waits for that.
    void Fence() {
        proto_wire::Writer w;
        w.WriteEnumField(proto::kFieldType, 99);
        Send(w.take());
        ASSERT_TRUE(PumpUntil(fence_, 20'000));
        sta_.RunSync([] {
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE)) {
                ::DispatchMessageW(&msg);
            }
        });
    }

    // Pastes from what is on the clipboard now, up to the end of the first read.
    void BeginPaste(const std::string& id) {
        ASSERT_NO_FATAL_FAILURE(OpenPaste());
        got_.clear();
        ASSERT_EQ(ReadOnce(), S_OK);
        ASSERT_TRUE(got_ == Contents(id, 0, kReadSize));
    }
    void OpenPaste() {
        if (object_ != nullptr) object_->Release();
        object_ = nullptr;
        IDataObject* object = nullptr;
        // Another program of this logon session may be on the same window
        // station and have the clipboard open for a moment.
        HRESULT opened = E_FAIL;
        for (int i = 0; i < 1000 && FAILED(opened); ++i) {
            opened = ::OleGetClipboard(&object);
            if (opened != CLIPBRD_E_CANT_OPEN) break;
            ::Sleep(5);
        }
        ASSERT_EQ(opened, S_OK);
        object_ = object;
        ASSERT_EQ(OpenFile(0), S_OK);
    }
    // A file of the paste that is running.
    HRESULT OpenFile(LONG index) {
        if (stream_ != nullptr) stream_->Release();
        stream_ = nullptr;
        FORMATETC fe{static_cast<CLIPFORMAT>(GetCfFileContents()), nullptr, DVASPECT_CONTENT, index,
                     TYMED_ISTREAM};
        STGMEDIUM medium{};
        const HRESULT hr = object_->GetData(&fe, &medium);
        if (SUCCEEDED(hr)) stream_ = medium.pstm;
        return hr;
    }
    HRESULT ReadOnce() {
        Bytes part(kReadSize);
        ULONG n = 0;
        const HRESULT hr = stream_->Read(part.data(), kReadSize, &n);
        if (SUCCEEDED(hr)) got_.insert(got_.end(), part.begin(), part.begin() + n);
        return hr;
    }
    HRESULT ReadRest() {
        while (got_.size() < kFileSize) {
            const std::size_t before = got_.size();
            const HRESULT hr = ReadOnce();
            if (FAILED(hr)) return hr;
            if (got_.size() == before) return E_UNEXPECTED;
        }
        return S_OK;
    }
    // The other direction: the parent asks for a file copied on this computer.
    dispatch_codec::ParsedFileChunkData AskHelper(const std::string& transfer_id) {
        auto answer = std::make_shared<std::promise<dispatch_codec::ParsedFileChunkData>>();
        auto future = answer->get_future();
        {
            std::lock_guard<std::mutex> lock(answer_mu_);
            answer_ = answer;
        }
        Send(dispatch_codec::EncodeFileChunkRequestOutbound(transfer_id, "0", 0, 1000));
        if (future.wait_for(std::chrono::seconds(20)) != std::future_status::ready) {
            ADD_FAILURE() << "no answer";
            return {};
        }
        return future.get();
    }
    void ExpectPasteCompletes(const std::string& id) {
        EXPECT_EQ(ReadRest(), S_OK);
        EXPECT_TRUE(got_ == Contents(id, 0, kFileSize));
    }

    // Some other program copies text.
    static void CopyElsewhere() {
        HWND hwnd = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                      ::GetModuleHandleW(nullptr), nullptr);
        ASSERT_NE(hwnd, nullptr);
        BOOL open = FALSE;
        for (int i = 0; i < 1000 && !open; ++i) {
            open = ::OpenClipboard(hwnd);
            if (!open) ::Sleep(5);
        }
        ASSERT_TRUE(open);
        ::EmptyClipboard();
        HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 4);
        *static_cast<wchar_t*>(::GlobalLock(h)) = L'x';
        ::GlobalUnlock(h);
        ::SetClipboardData(CF_UNICODETEXT, h);
        ::CloseClipboard();
        ::DestroyWindow(hwnd);
    }

    Bytes            got_;
    std::atomic<int> ready_{0};
    // A connection whose first frame was not READY.
    std::atomic<bool> not_ready_first_{false};

private:
    bool Io(bool write, void* data, DWORD len) {
        auto*  p  = static_cast<std::uint8_t*>(data);
        HANDLE ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool   ok = true;
        while (ok && len > 0) {
            OVERLAPPED ov{};
            ov.hEvent = ev;
            const BOOL done = write ? ::WriteFile(pipe_, p, len, nullptr, &ov)
                                    : ::ReadFile(pipe_, p, len, nullptr, &ov);
            DWORD n = 0;
            ok = done || ::GetLastError() == ERROR_IO_PENDING;
            // CancelIoEx misses an operation that begins right after it.
            while (ok && ::WaitForSingleObject(ev, 50) == WAIT_TIMEOUT) {
                if (leaving_) ::CancelIoEx(pipe_, &ov);
            }
            ok = ok && ::GetOverlappedResult(pipe_, &ov, &n, TRUE) && n > 0;
            p += n;
            len -= n;
        }
        ::CloseHandle(ev);
        return ok;
    }

    void ParentLoop() {
        for (bool first = true; !leaving_; first = false) {
            std::uint32_t len = 0;
            if (!Io(false, &len, sizeof(len)) || len > 16 * 1024 * 1024) return;
            Bytes raw(len);
            if (!Io(false, raw.data(), len)) return;
            dispatch_codec::ParsedHelperMessage msg;
            if (!dispatch_codec::ParseHelperMessage(raw, msg)) return;
            if (first && msg.type != HelperMessageType::Ready) not_ready_first_ = true;
            if (msg.type == HelperMessageType::Ready) ++ready_;
            if (msg.type == HelperMessageType::Error) ::SetEvent(fence_);
            if (msg.type == HelperMessageType::FileChunkData) {
                dispatch_codec::ParsedFileChunkData chunk;
                if (!dispatch_codec::ParseFileChunkData(msg.file_chunk_data_ptr, msg.file_chunk_data_len, chunk)) return;
                std::lock_guard<std::mutex> lock(answer_mu_);
                if (const auto answer = std::exchange(answer_, nullptr)) answer->set_value(std::move(chunk));
            }
            if (msg.type != HelperMessageType::FileChunkRequest) continue;
            dispatch_codec::ParsedFileChunkRequest req;
            if (!dispatch_codec::ParseFileChunkRequest(msg.file_chunk_request_ptr,
                                                       msg.file_chunk_request_len, req)) return;
            if (on_request_ && !on_request_(req)) continue;
            const Bytes data = Contents(ContentsId(req.transfer_id, req.file_id), req.offset, req.size);
            Send(dispatch_codec::EncodeFileChunkData(req.transfer_id, req.file_id, req.offset, data.data(),
                                                     data.size(), req.offset + data.size() >= kFileSize, {}));
        }
    }

    static inline int           serial_ = 0;
    std::wstring                name_;
    std::atomic<bool>           leaving_{false};
    IDataObject*                object_{nullptr};
    StaWorker                   sta_;
    std::unique_ptr<PipeServer> server_;
    std::unique_ptr<Dispatcher> dispatcher_;
    std::thread                 serve_, parent_;
    HANDLE                      pipe_{INVALID_HANDLE_VALUE};
    HANDLE                      fence_{nullptr};
    std::mutex                  write_mu_;
    std::mutex                  answer_mu_;
    std::shared_ptr<std::promise<dispatch_codec::ParsedFileChunkData>> answer_;
    IStream*                    stream_{nullptr};
};

}  // namespace

TEST_F(PasteTest, TheSameFilesAnnouncedAgainDoNotEndIt) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    const DWORD sequence = ::GetClipboardSequenceNumber();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    EXPECT_EQ(::GetClipboardSequenceNumber(), sequence) << "the clipboard was set again";
    ExpectPasteCompletes("one");
}

TEST_F(PasteTest, OtherFilesDoNotEndItAndServeTheNextPaste) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    Send(Announcement(ClipboardContentType::Files, "two"));
    Fence();
    ExpectPasteCompletes("one");
    ASSERT_NO_FATAL_FAILURE(BeginPaste("two"));
    ExpectPasteCompletes("two");
}

TEST_F(PasteTest, FilesAnnouncedWhileAChunkIsOutstandingDoNotEndIt) {
    for (const std::string next : {"one", "two"}) {
        SCOPED_TRACE(next);
        Send(Announcement(ClipboardContentType::Files, "one"));
        Fence();
        std::atomic<bool> announced{false};
        on_request_ = [&](const dispatch_codec::ParsedFileChunkRequest& req) {
            if (req.offset > 0 && !announced.exchange(true)) {
                Send(Announcement(ClipboardContentType::Files, next));
            }
            return true;
        };
        ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
        ExpectPasteCompletes("one");
        EXPECT_TRUE(announced.load());
        Fence();
        on_request_ = nullptr;
    }
}

TEST_F(PasteTest, TextOrAnImageEndsIt) {
    const Bytes other[] = {Announcement(ClipboardContentType::Text, "t"),
                           Announcement(ClipboardContentType::Image, "i"), SetText("hello")};
    for (const Bytes& message : other) {
        SCOPED_TRACE(&message - other);
        Send(Announcement(ClipboardContentType::Files, "one"));
        Fence();
        ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
        Send(message);
        Fence();
        EXPECT_EQ(ReadRest(), STG_E_REVERTED);
    }
}

TEST_F(PasteTest, TextEndsAWaitForAChunkAtOnce) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    std::atomic<bool> sent{false};
    on_request_ = [&](const dispatch_codec::ParsedFileChunkRequest& req) {
        if (req.offset == 0) return true;
        if (!sent.exchange(true)) Send(Announcement(ClipboardContentType::Text, "t"));
        return false;
    };
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    const ULONGLONG start = ::GetTickCount64();
    EXPECT_EQ(ReadRest(), STG_E_REVERTED);
    EXPECT_LT(::GetTickCount64() - start, kPromptMs);
}

TEST_F(PasteTest, AnotherOwnerEndsIt) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    ASSERT_NO_FATAL_FAILURE(CopyElsewhere());
    Fence();
    EXPECT_EQ(ReadRest(), STG_E_REVERTED);
}

TEST_F(PasteTest, TextAlsoEndsAPasteFromFilesReplacedEarlier) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    Send(Announcement(ClipboardContentType::Files, "two"));
    Send(Announcement(ClipboardContentType::Text, "t"));
    Fence();
    EXPECT_EQ(ReadRest(), STG_E_REVERTED);
}

TEST_F(PasteTest, FilesAnnouncedAfterTextCanBePasted) {
    // The same announcement again is a repetition only while it is current.
    Send(Announcement(ClipboardContentType::Files, "one"));
    Send(Announcement(ClipboardContentType::Text, "t"));
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    ExpectPasteCompletes("one");
}

TEST_F(PasteTest, TheFilesNotOpenedYetEndWithIt) {
    // Explorer keeps the data object while it copies one file after the other.
    Send(Announcement(ClipboardContentType::Files, "one", 3));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    ExpectPasteCompletes("one");
    ASSERT_NO_FATAL_FAILURE(CopyElsewhere());
    Fence();
    // OLE replaces the helper's STG_E_REVERTED with an error of its own.
    EXPECT_TRUE(FAILED(OpenFile(1)));
    // Files on the clipboard again do not bring the old paste back.
    Send(Announcement(ClipboardContentType::Files, "two"));
    Fence();
    EXPECT_TRUE(FAILED(OpenFile(2)));
    ASSERT_NO_FATAL_FAILURE(BeginPaste("two"));
    ExpectPasteCompletes("two");
}

TEST_F(PasteTest, TheFilesNotOpenedYetSurviveOtherFiles) {
    Send(Announcement(ClipboardContentType::Files, "one", 3));
    Fence();
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    ExpectPasteCompletes("one");
    Send(Announcement(ClipboardContentType::Files, "two"));
    Fence();
    for (const LONG file : {1, 2}) {
        ASSERT_EQ(OpenFile(file), S_OK);
        got_.clear();
        ExpectPasteCompletes(ContentsId("one", std::to_string(file)));
    }
}

TEST_F(PasteTest, ALostConnectionInterruptsItOnlyUntilTheNext) {
    Send(Announcement(ClipboardContentType::Files, "one"));
    Fence();
    std::thread       reconnect;
    std::atomic<bool> lost{false};
    // The request is never answered: it goes down with the connection.
    on_request_ = [&](const dispatch_codec::ParsedFileChunkRequest& req) {
        if (req.offset == 0 || lost.exchange(true)) return true;
        reconnect = std::thread([this] {
            Disconnect();
            Connect();
            // A parent announces its clipboard again after it reconnects.
            Send(Announcement(ClipboardContentType::Files, "one"));
        });
        return false;
    };
    ASSERT_NO_FATAL_FAILURE(BeginPaste("one"));
    const ULONGLONG start = ::GetTickCount64();
    ExpectPasteCompletes("one");
    EXPECT_LT(::GetTickCount64() - start, kPromptMs) << "waited for the reply that could not come";
    EXPECT_TRUE(lost.load());
    if (reconnect.joinable()) reconnect.join();
    Fence();
    EXPECT_EQ(ready_.load(), 2);
    EXPECT_FALSE(not_ready_first_.load());
}

// Disabled: ReadClipboardRaw has the clipboard open when ReadVirtualFiles calls
// OleGetClipboard, which then fails, so files without a path are never reported.
// Passes once that is fixed. Leviathan has to serve such files to its lazy
// route first: reported today, they would replace the text or image that is.
TEST_F(PasteTest, DISABLED_AFileWithoutAPathIsNotMistakenForAnotherOfItsName) {
    const auto copy = [&](const char* id, std::uint64_t size) {
        auto program = std::make_unique<MailProgram>(id, size);
        EXPECT_EQ(program->Copied(), S_OK);
        Fence();
        return program;
    };
    auto program = copy("mail one", 5000);
    auto got     = AskHelper("m1");
    EXPECT_EQ(got.error, "");
    EXPECT_TRUE(got.data == Contents("mail one", 0, 1000));

    program = copy("mail two", 6000);
    EXPECT_EQ(AskHelper("m1").error, "no longer on the clipboard");
    got = AskHelper("m2");
    EXPECT_EQ(got.error, "");
    EXPECT_TRUE(got.data == Contents("mail two", 0, 1000));

    program = copy("mail one", 5000);
    got     = AskHelper("m1");
    EXPECT_EQ(got.error, "");
    EXPECT_TRUE(got.data == Contents("mail one", 0, 1000));
}

// ─── Isolation ────────────────────────────────────────────────────────────

namespace {

std::wstring NameOf(HANDLE object) {
    wchar_t name[256]{};
    DWORD   needed = 0;
    ::GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), &needed);
    return name;
}

bool IsInteractive(HWINSTA station) {
    const std::wstring name = NameOf(station);
    return name.empty() || _wcsicmp(name.c_str(), L"WinSta0") == 0;
}

int RunIsolated() {
    // All unnamed window stations of a logon session are the same one; this is
    // the lock helper_bench takes for it.
    HANDLE only_one = ::CreateMutexW(nullptr, FALSE, L"Local\\leviathan-helper-bench");
    const DWORD r = ::WaitForSingleObject(only_one, 120'000);
    if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED) return 3;

    const HWINSTA user    = ::GetProcessWindowStation();
    const HWINSTA station = ::CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    if (station == nullptr || IsInteractive(station) || !::SetProcessWindowStation(station)) return 3;
    const HDESK desktop = ::CreateDesktopW(L"dispatch_test", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    ::SetProcessWindowStation(user);
    if (desktop == nullptr) return 3;

    std::wstring where = NameOf(station) + L"\\dispatch_test";
    std::wstring exe(32'768, L'\0');
    exe.resize(::GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    ::SetEnvironmentVariableW(L"LH_DISPATCH_TEST_ISOLATED", L"1");
    STARTUPINFOW si{};
    si.cb         = sizeof(si);
    si.lpDesktop  = where.data();
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    std::wstring command = ::GetCommandLineW();
    if (!::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        return 3;
    }
    DWORD code = 3;
    if (::WaitForSingleObject(pi.hProcess, 180'000) != WAIT_OBJECT_0) ::TerminateProcess(pi.hProcess, 3);
    ::WaitForSingleObject(pi.hProcess, 5'000);
    ::GetExitCodeProcess(pi.hProcess, &code);
    return static_cast<int>(code);
}

}  // namespace

int main(int argc, char** argv) {
    if (::GetEnvironmentVariableW(L"LH_DISPATCH_TEST_ISOLATED", nullptr, 0) == 0) {
        const int code = RunIsolated();
        if (code == 3) std::fprintf(stderr, "could not run on a private window station\n");
        return code;
    }
    if (IsInteractive(::GetProcessWindowStation())) {
        std::fprintf(stderr, "refusing to use the clipboard of the interactive session\n");
        return 3;
    }
    ::testing::InitGoogleTest(&argc, argv);
    if (FAILED(::OleInitialize(nullptr))) return 3;
    const int code = RUN_ALL_TESTS();
    ::OleUninitialize();
    return code;
}
