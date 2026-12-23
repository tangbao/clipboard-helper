// helper_bench — end-to-end benchmark for leviathan-clipboard-helper.exe.
//
// Drives a real helper process over its named pipe, playing both the parent
// (leviathan / shen) and the other applications on the desktop. Only the wire
// protocol and the Win32 clipboard are used, so any two helper builds can be
// compared:
//
//   helper_bench --helper new.exe [--baseline old.exe] [--filter file]
//                [--max-regression 25] [--smoke] [--list]
//
// With --baseline every scenario alternates between the two builds, so slow
// drift in machine load hits both sides. --max-regression makes the process
// exit 1 when a scenario is slower than the baseline by more than that
// percentage in both its median and its best round, and by more than
// kNoiseFloorMs. A burst of load moves the median, a real regression both.
//
// Scenarios in which something goes wrong check the new build only. An older
// one may fail them, or wait differently by design, so they are not run on the
// baseline and take no part in the comparison.
//
// --smoke runs every scenario once and only the content checks matter; ctest
// uses it as an end-to-end regression test.
//
// The clipboard belongs to a window station. The benchmark creates a private
// one and starts the helper inside it, so the user's clipboard is neither read
// nor changed and a helper already serving the session is unaffected.
//
// Every scenario checks the bytes it receives: a fast wrong answer fails.

#include <windows.h>
#include <mmsystem.h>
#include <ole2.h>
#include <psapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_ops.h"
#include "dispatch_codec.h"
#include "helper_proto.h"
#include "proto_wire.h"
#include "wic_image.h"

using namespace leviathan::clipboard_helper;
using proto::ClipboardContentType;
using proto::HelperMessageType;
using Bytes = std::vector<std::uint8_t>;

namespace {

constexpr DWORD  kReplyTimeoutMs = 30'000;
constexpr double kNoiseFloorMs   = 0.5;
constexpr double kCpuTickMs      = 1000.0 / 64;  // step of GetProcessTimes
constexpr std::size_t KiB = 1024;
constexpr std::size_t MiB = 1024 * KiB;

[[noreturn]] void Fail(const std::string& what) {
    throw std::runtime_error(what + " (lastError=" + std::to_string(::GetLastError()) + ")");
}

double NowMs() {
    static const double freq = [] {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER t{};
    ::QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / freq;
}

struct Handle {
    HANDLE h{nullptr};
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    ~Handle() { if (h != nullptr && h != INVALID_HANDLE_VALUE) ::CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

// ─── Isolation ────────────────────────────────────────────────────────────

std::wstring g_desktop;  // "<window station>\<desktop>" for STARTUPINFO

std::wstring ObjectName(HANDLE obj) {
    wchar_t name[256]{};
    DWORD needed = 0;
    if (!::GetUserObjectInformationW(obj, UOI_NAME, name, sizeof(name), &needed)) {
        Fail("GetUserObjectInformation");
    }
    return name;
}

// Must run before this thread creates a window.
void EnterPrivateWindowStation() {
    // An unnamed window station is one per logon session, so a second run
    // would share its clipboard. Held until the process exits.
    HANDLE only_one = ::CreateMutexW(nullptr, FALSE, L"Local\\leviathan-helper-bench");
    if (only_one == nullptr) Fail("CreateMutex");
    const DWORD r = ::WaitForSingleObject(only_one, 120'000);
    if (r != WAIT_OBJECT_0 && r != WAIT_ABANDONED) {
        throw std::runtime_error("another helper_bench is still running");
    }
    HWINSTA station = ::CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    if (station == nullptr) Fail("CreateWindowStation");
    const std::wstring name = ObjectName(station);
    if (_wcsicmp(name.c_str(), L"WinSta0") == 0) {
        throw std::runtime_error("refusing to run on the interactive window station");
    }
    if (!::SetProcessWindowStation(station)) Fail("SetProcessWindowStation");
    HDESK desktop = ::CreateDesktopW(L"helper_bench", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (desktop == nullptr) Fail("CreateDesktop");
    if (!::SetThreadDesktop(desktop)) Fail("SetThreadDesktop");
    g_desktop = name + L"\\helper_bench";
}

// Waits for `event` while dispatching this thread's window messages: the
// benchmark owns clipboard contents, so the helper's EmptyClipboard sends
// WM_DESTROYCLIPBOARD here and blocks until it is handled.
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

// ─── Helper process + pipe client ─────────────────────────────────────────

struct Usage {
    double cpu_ms{0};
    double peak_mib{0};
};

class HelperClient {
public:
    // Called on the reader thread for DATA_REQUEST / FILE_CHUNK_REQUEST.
    using RequestHandler = std::function<void(HelperMessageType, const Bytes&)>;

    explicit HelperClient(const std::wstring& exe) {
        static std::atomic<int> serial{0};
        const std::wstring pipe = L"\\\\.\\pipe\\helper-bench-" +
            std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(++serial);

        // The parent points the helper's stderr at its log file; do the same
        // so the cost of logging is part of the measurement.
        wchar_t dir[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, dir);
        const std::wstring log = std::wstring(dir) + L"helper_bench_" +
            std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(serial.load()) + L".log";
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        Handle log_file(::CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      &sa, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
        if (log_file.h == INVALID_HANDLE_VALUE) Fail("create helper log");

        std::wstring cmd = L"\"" + exe + L"\" --pipe-name=" + pipe +
                           L" --parent-pid=" + std::to_wstring(::GetCurrentProcessId());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.lpDesktop  = g_desktop.data();
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdError  = log_file.h;
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
            Fail("start helper");
        }
        ::CloseHandle(pi.hThread);
        process_.h = pi.hProcess;

        const ULONGLONG deadline = ::GetTickCount64() + 10'000;
        for (;;) {
            pipe_.h = ::CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (pipe_.h != INVALID_HANDLE_VALUE) break;
            if (::GetTickCount64() > deadline ||
                ::WaitForSingleObject(process_.h, 0) == WAIT_OBJECT_0) {
                ::TerminateProcess(process_.h, 1);
                Fail("connect to helper");
            }
            ::Sleep(5);
        }
        arrived_.h = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        reader_ = std::thread([this] { ReadLoop(); });
        try {
            Expect(HelperMessageType::Ready);
        } catch (...) {
            Shutdown();
            throw;
        }
    }

    ~HelperClient() { Shutdown(); }

    void SetRequestHandler(RequestHandler h) {
        std::lock_guard<std::mutex> lock(mu_);
        on_request_ = std::move(h);
    }

    void Send(const Bytes& payload) {
        std::lock_guard<std::mutex> lock(write_mu_);
        const auto len = static_cast<std::uint32_t>(payload.size());
        // Two writes, like leviathan's helperIPC.SendRaw.
        if (!Io(true, const_cast<std::uint32_t*>(&len), sizeof(len)) ||
            !Io(true, const_cast<std::uint8_t*>(payload.data()), len)) {
            Fail("pipe write");
        }
    }

    // Returns the next message of `type`, discarding others. An ERROR frame
    // that was not asked for fails the scenario.
    Bytes Expect(HelperMessageType type) {
        for (;;) {
            Message m;
            {
                std::unique_lock<std::mutex> lock(mu_);
                if (!inbox_.empty()) {
                    m = std::move(inbox_.front());
                    inbox_.pop_front();
                } else if (closed_) {
                    throw std::runtime_error("helper closed the pipe");
                }
            }
            if (m.raw.empty()) {
                if (!PumpUntil(arrived_.h, kReplyTimeoutMs)) {
                    throw std::runtime_error("timed out waiting for message type " +
                                             std::to_string(static_cast<int>(type)));
                }
                continue;
            }
            if (m.type == type) return std::move(m.raw);
            if (m.type == HelperMessageType::Error) throw std::runtime_error("helper sent ERROR");
        }
    }

    // A successful SET_CLIPBOARD / ANNOUNCE_DELAYED has no reply. The helper
    // handles frames in order, so the ERROR for an unknown type marks the
    // point where everything sent earlier has been carried out.
    void Fence() {
        proto_wire::Writer w;
        w.WriteEnumField(proto::kFieldType, 99);
        Send(w.take());
        Expect(HelperMessageType::Error);
    }

    void DropInbox() {
        std::lock_guard<std::mutex> lock(mu_);
        inbox_.clear();
    }

    Usage GetUsage() const {
        Usage u;
        FILETIME created{}, exited{}, kernel{}, user{};
        ::GetProcessTimes(process_.h, &created, &exited, &kernel, &user);
        auto ms = [](FILETIME f) {
            return static_cast<double>((static_cast<std::uint64_t>(f.dwHighDateTime) << 32) |
                                       f.dwLowDateTime) / 10'000.0;
        };
        u.cpu_ms = ms(kernel) + ms(user);
        PROCESS_MEMORY_COUNTERS pmc{};
        ::GetProcessMemoryInfo(process_.h, &pmc, sizeof(pmc));
        u.peak_mib = static_cast<double>(pmc.PeakPagefileUsage) / static_cast<double>(MiB);
        return u;
    }

private:
    struct Message {
        HelperMessageType type{HelperMessageType::Unspecified};
        Bytes raw;
    };

    bool Io(bool write, void* data, DWORD len) {
        auto* p = static_cast<std::uint8_t*>(data);
        Handle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        while (len > 0) {
            OVERLAPPED ov{};
            ov.hEvent = ev.h;
            const BOOL ok = write ? ::WriteFile(pipe_.h, p, len, nullptr, &ov)
                                  : ::ReadFile(pipe_.h, p, len, nullptr, &ov);
            if (!ok && ::GetLastError() != ERROR_IO_PENDING) return false;
            DWORD n = 0;
            if (!::GetOverlappedResult(pipe_.h, &ov, &n, TRUE) || n == 0) return false;
            p += n;
            len -= n;
        }
        return true;
    }

    void ReadLoop() {
        for (;;) {
            std::uint32_t len = 0;
            Bytes raw;
            bool ok = Io(false, &len, sizeof(len)) && len <= 16 * MiB;
            if (ok) {
                raw.resize(len);
                ok = Io(false, raw.data(), len);
            }
            dispatch_codec::ParsedHelperMessage parsed;
            ok = ok && dispatch_codec::ParseHelperMessage(raw, parsed);
            if (!ok) {
                std::lock_guard<std::mutex> lock(mu_);
                closed_ = true;
                ::SetEvent(arrived_.h);
                return;
            }
            RequestHandler handler;
            if (parsed.type == HelperMessageType::DataRequest ||
                parsed.type == HelperMessageType::FileChunkRequest) {
                std::lock_guard<std::mutex> lock(mu_);
                handler = on_request_;
            }
            if (handler) {
                // A failed reply surfaces as a failed read in the scenario.
                try { handler(parsed.type, raw); } catch (const std::exception&) {}
                continue;
            }
            std::lock_guard<std::mutex> lock(mu_);
            inbox_.push_back({parsed.type, std::move(raw)});
            ::SetEvent(arrived_.h);
        }
    }

    void Shutdown() {
        if (!reader_.joinable()) return;
        proto_wire::Writer w;
        w.WriteEnumField(proto::kFieldType, static_cast<int>(HelperMessageType::Shutdown));
        try { Send(w.take()); } catch (const std::exception&) {}
        if (!PumpUntil(process_.h, 5'000)) ::TerminateProcess(process_.h, 1);
        ::CancelIoEx(pipe_.h, nullptr);
        reader_.join();
        on_request_ = nullptr;
    }

    Handle                  process_;
    Handle                  pipe_;
    Handle                  arrived_;
    std::thread             reader_;
    std::mutex              write_mu_;
    std::mutex              mu_;
    std::deque<Message>     inbox_;
    RequestHandler          on_request_;
    bool                    closed_{false};
};

// ─── Message building / checking ──────────────────────────────────────────

Bytes Envelope(HelperMessageType type, std::uint32_t field, const Bytes& inner) {
    proto_wire::Writer w;
    w.WriteEnumField(proto::kFieldType, static_cast<int>(type));
    w.WriteSubMessageField(field, inner);
    return w.take();
}

Bytes SetClipboardMsg(ClipboardContentType type, const std::uint8_t* data, std::size_t len) {
    proto_wire::Writer w;
    w.WriteEnumField(proto::kCDFieldContentType, static_cast<int>(type));
    w.WriteBytesField(proto::kCDFieldPayload, data, len);
    return Envelope(HelperMessageType::SetClipboard, proto::kFieldClipboardData, w.take());
}

Bytes GetClipboardMsg() {
    proto_wire::Writer w;
    w.WriteEnumField(proto::kFieldType, static_cast<int>(HelperMessageType::GetClipboard));
    return w.take();
}

dispatch_codec::ParsedClipboardData ClipboardDataOf(const Bytes& raw) {
    dispatch_codec::ParsedHelperMessage msg;
    dispatch_codec::ParsedClipboardData data;
    if (!dispatch_codec::ParseHelperMessage(raw, msg) || msg.clipboard_data_ptr == nullptr ||
        !dispatch_codec::ParseClipboardData(msg.clipboard_data_ptr, msg.clipboard_data_len, data)) {
        throw std::runtime_error("malformed clipboard message");
    }
    return data;
}

// Position-dependent file contents, so a chunk served from the wrong file or
// offset is detected.
void FillPattern(std::uint8_t* dst, std::size_t len, std::uint64_t offset, std::uint32_t seed) {
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint64_t p = offset + i;
        dst[i] = static_cast<std::uint8_t>((p ^ (p >> 8) ^ (p >> 16)) + seed * 37u);
    }
}

// ─── Clipboard access as "another application" ────────────────────────────

class OtherApp {
public:
    OtherApp() {
        hwnd_ = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                  ::GetModuleHandleW(nullptr), nullptr);
        if (hwnd_ == nullptr) Fail("CreateWindow");
    }
    ~OtherApp() { ::DestroyWindow(hwnd_); }
    OtherApp(const OtherApp&) = delete;
    OtherApp& operator=(const OtherApp&) = delete;

    void Copy(UINT format, const Bytes& data) {
        HGLOBAL h = ::GlobalAlloc(GMEM_MOVEABLE, data.size());
        if (h == nullptr) Fail("GlobalAlloc");
        std::memcpy(::GlobalLock(h), data.data(), data.size());
        ::GlobalUnlock(h);
        Open();
        ::EmptyClipboard();
        const bool ok = ::SetClipboardData(format, h) != nullptr;
        ::CloseClipboard();
        if (!ok) Fail("SetClipboardData");
    }

    Bytes Paste(UINT format) {
        Open();
        HANDLE h = ::GetClipboardData(format);
        Bytes out;
        if (h != nullptr) {
            const auto* p = static_cast<const std::uint8_t*>(::GlobalLock(h));
            out.assign(p, p + ::GlobalSize(h));
            ::GlobalUnlock(h);
        }
        ::CloseClipboard();
        if (out.empty()) throw std::runtime_error("paste returned nothing");
        return out;
    }

private:
    void Open() {
        for (int i = 0; i < 2000; ++i) {
            if (::OpenClipboard(hwnd_)) return;
            ::Sleep(1);
        }
        Fail("OpenClipboard");
    }
    HWND hwnd_{nullptr};
};

// ─── Test data ────────────────────────────────────────────────────────────

std::uint32_t NextRandom(std::uint32_t& s) {
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}

// Screenshot-like: flat panels, text-like marks, and a noisy photo quarter.
BgraImage MakeScreenshot(int width, int height) {
    BgraImage img;
    img.width = width;
    img.height = height;
    img.pixels.resize(static_cast<std::size_t>(width) * height * 4);
    std::uint32_t rng = 0x12345678;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * width + x) * 4];
            int b = 246, g = 244, r = 243;
            if (x < width / 6) { b = 58; g = 48; r = 40; }
            if (x > width / 2 && y > height / 2) {
                const int n = static_cast<int>(NextRandom(rng) & 7);
                b = 80 + (x * 120) / width + n;
                g = 60 + (y * 150) / height + n;
                r = 40 + ((x + y) * 160) / (width + height) + n;
            } else if (y % 20 < 12 && (static_cast<std::uint32_t>(x / 2) * 2654435761u >> 29) < 3 &&
                       ((x / 3 + y / 2) * 7 % 5) < 2) {
                b = g = r = 30 + (x % 3) * 40;
            }
            p[0] = static_cast<std::uint8_t>(b);
            p[1] = static_cast<std::uint8_t>(g);
            p[2] = static_cast<std::uint8_t>(r);
            p[3] = 0xFF;
        }
    }
    return img;
}

struct TestImage {
    BgraImage bgra;
    Bytes     png;
    Bytes     dibv5;
    explicit TestImage(int w, int h) : bgra(MakeScreenshot(w, h)) {
        if (!BgraToPng(bgra, png)) throw std::runtime_error("encode test image");
        dibv5 = BuildCfDibV5Payload(w, h, bgra.pixels.data(), bgra.pixels.size());
    }
};

const TestImage& Image1080p() { static const TestImage i(1920, 1080); return i; }
const TestImage& Image4K()    { static const TestImage i(3840, 2160); return i; }

// Files on disk, removed at exit. Contents follow FillPattern(seed = index).
class TempFiles {
public:
    TempFiles(const wchar_t* tag, std::size_t count, std::size_t size) : size_(size) {
        wchar_t base[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, base);
        dir_ = std::wstring(base) + L"helper_bench_" + std::to_wstring(::GetCurrentProcessId()) + tag;
        if (!::CreateDirectoryW(dir_.c_str(), nullptr)) Fail("create temp dir");
        try {
            Write(count, size);
            Warm();
        } catch (...) {
            Remove();
            throw;
        }
    }
    ~TempFiles() { Remove(); }
    TempFiles(const TempFiles&) = delete;
    TempFiles& operator=(const TempFiles&) = delete;

    const std::vector<std::wstring>& paths() const { return paths_; }
    std::size_t size() const { return size_; }

private:
    void Write(std::size_t count, std::size_t size) {
        Bytes buf(std::min(size, MiB));
        for (std::size_t i = 0; i < count; ++i) {
            paths_.push_back(dir_ + L"\\file_" + std::to_wstring(i) + L".bin");
            Handle f(::CreateFileW(paths_.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr));
            if (f.h == INVALID_HANDLE_VALUE) Fail("create temp file");
            for (std::size_t off = 0; off < size; off += buf.size()) {
                const std::size_t n = std::min(buf.size(), size - off);
                FillPattern(buf.data(), n, off, static_cast<std::uint32_t>(i));
                DWORD wrote = 0;
                if (!::WriteFile(f.h, buf.data(), static_cast<DWORD>(n), &wrote, nullptr) || wrote != n) {
                    Fail("write temp file");
                }
            }
        }
    }
    // The first reader of a new file pays for the cache and the virus scanner,
    // and that should not be the build that happens to run first.
    void Warm() {
        Bytes buf(MiB);
        for (const auto& p : paths_) {
            Handle f(::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
            if (f.h == INVALID_HANDLE_VALUE) Fail("open temp file");
            DWORD n = 0;
            while (::ReadFile(f.h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n > 0) {}
        }
    }
    void Remove() {
        for (const auto& p : paths_) ::DeleteFileW(p.c_str());
        ::RemoveDirectoryW(dir_.c_str());
    }

    std::wstring              dir_;
    std::vector<std::wstring> paths_;
    std::size_t               size_;
};

const TempFiles& BigFile()    { static const TempFiles f(L"_big", 1, 64 * MiB); return f; }
const TempFiles& SmallFiles() { static const TempFiles f(L"_small", 1000, 4 * KiB); return f; }

// Sends each reply `latency_ms` after its request arrived. Requests in flight
// together wait together, as they do on a network.
class DelayedSender {
public:
    DelayedSender(HelperClient& client, DWORD latency_ms)
        : client_(client), latency_ms_(latency_ms), thread_([this] { Loop(); }) {}
    ~DelayedSender() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    DelayedSender(const DelayedSender&) = delete;
    DelayedSender& operator=(const DelayedSender&) = delete;

    // `before_send` runs right before the reply leaves.
    void Reply(Bytes payload, std::function<void()> before_send) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            queue_.push_back({NowMs() + latency_ms_, std::move(payload), std::move(before_send)});
        }
        cv_.notify_all();
    }

private:
    struct Item { double due; Bytes payload; std::function<void()> before_send; };
    void Loop() {
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            Item item = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            const double wait = item.due - NowMs();
            if (wait > 0) ::Sleep(static_cast<DWORD>(std::ceil(wait)));
            item.before_send();
            // A failed reply surfaces as a failed read in the scenario.
            try { client_.Send(item.payload); } catch (const std::exception&) {}
            lock.lock();
        }
    }

    HelperClient&           client_;
    DWORD                   latency_ms_;
    std::mutex              mu_;
    std::condition_variable cv_;
    std::deque<Item>        queue_;
    bool                    stop_{false};
    std::thread             thread_;
};

// ─── Scenarios ────────────────────────────────────────────────────────────

// A scenario prepares state for one helper process and returns the timed
// operation; that operation returns the milliseconds to record.
using Operation = std::function<double()>;

struct Scenario {
    std::string name;
    std::size_t bytes;   // moved per operation, 0 = no throughput column
    int         rounds;  // per helper build
    std::function<Operation(HelperClient&, OtherApp&)> prepare;
    bool        check_only{false};  // not compared with a baseline
};

void CopyFiles(HelperClient& c, OtherApp& app, const TempFiles& files) {
    app.Copy(CF_HDROP, BuildCfHdropPayload(files.paths()));
    const Bytes raw = c.Expect(HelperMessageType::ClipboardChanged);
    if (ClipboardDataOf(raw).files.size() != files.paths().size()) {
        throw std::runtime_error("CLIPBOARD_CHANGED lists the wrong number of files");
    }
}

// Local → remote: the parent pulls file contents with FILE_CHUNK_REQUEST.
// `depth` requests are kept outstanding, 1 = strict request/reply.
Scenario FileRead(const char* name, const TempFiles& (*files)(), std::size_t file_count,
                  std::size_t file_size, std::uint32_t chunk, int depth, int rounds) {
    return {name, file_count * file_size, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        CopyFiles(c, app, files());
        return [=, &c] {
            struct Req { std::size_t file; std::uint64_t offset; };
            std::vector<Req> plan;
            for (std::size_t f = 0; f < file_count; ++f) {
                for (std::uint64_t o = 0; o < file_size; o += chunk) plan.push_back({f, o});
            }
            std::vector<Bytes> replies;
            replies.reserve(plan.size());
            std::size_t sent = 0;
            const double t0 = NowMs();
            while (replies.size() < plan.size()) {
                while (sent < plan.size() && sent - replies.size() < static_cast<std::size_t>(depth)) {
                    c.Send(dispatch_codec::EncodeFileChunkRequestOutbound(
                        "bench", std::to_string(plan[sent].file), plan[sent].offset, chunk));
                    ++sent;
                }
                replies.push_back(c.Expect(HelperMessageType::FileChunkData));
            }
            const double ms = NowMs() - t0;

            Bytes want(chunk);
            for (std::size_t i = 0; i < plan.size(); ++i) {
                dispatch_codec::ParsedHelperMessage msg;
                dispatch_codec::ParsedFileChunkData d;
                const auto n = static_cast<std::size_t>(
                    std::min<std::uint64_t>(chunk, file_size - plan[i].offset));
                FillPattern(want.data(), n, plan[i].offset, static_cast<std::uint32_t>(plan[i].file));
                if (!dispatch_codec::ParseHelperMessage(replies[i], msg) ||
                    !dispatch_codec::ParseFileChunkData(msg.file_chunk_data_ptr, msg.file_chunk_data_len, d) ||
                    !d.error.empty() || d.offset != plan[i].offset || d.data.size() != n ||
                    std::memcmp(d.data.data(), want.data(), n) != 0) {
                    throw std::runtime_error("wrong file chunk contents");
                }
            }
            return ms;
        };
    }};
}

// Something that goes wrong half-way through a paste.
enum class Fault {
    None,
    Outage,         // every request is refused for a second, then all is well
    Repeated,       // the peer announces the same clipboard again
    Replaced,       // the peer announces other files: the paste goes on
    TakenOver,      // another application copies text: the paste must end
    SourceChanged,  // the peer reports the file changed: the paste must end
    Missing,        // no chunk is ever served: the paste must end soon
    OneMissing,     // one file of many is refused: only that one fails, soon
};
constexpr double kOutageMs = 1'000;

// Remote → local: another application reads the virtual files the helper
// published, and the helper pulls every chunk from the parent. `latency_ms`
// delays each reply like a network round trip. With `streams` > 1 every file is
// read that many times in turns, like pasting it into two folders at once.
Scenario FilePaste(const char* name, std::size_t file_count, std::size_t file_size,
                   ULONG read_size, DWORD latency_ms, int rounds, std::size_t streams = 1,
                   Fault fault = Fault::None) {
    Scenario scenario{name, streams * file_count * file_size, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        // Replies are prebuilt per file so the parent side stays cheap.
        auto contents = std::make_shared<std::vector<Bytes>>(file_count);
        for (std::size_t f = 0; f < file_count; ++f) {
            (*contents)[f].resize(file_size);
            FillPattern((*contents)[f].data(), file_size, 0, static_cast<std::uint32_t>(f));
        }
        // Requests not answered yet; like the real parents, refuse a second
        // one for the same chunk.
        struct Pending {
            std::mutex            mu;
            std::set<std::string> keys;
            double                fault_at{0};  // when the fault began, 0 = not yet
            int                   after{0};     // requests since then
            std::function<void()> announce;     // sends what the fault announces
        };
        auto pending = std::make_shared<Pending>();
        std::shared_ptr<DelayedSender> delayed;
        if (latency_ms > 0) delayed = std::make_shared<DelayedSender>(c, latency_ms);
        c.SetRequestHandler([&c, contents, pending, delayed, fault, file_count, file_size](HelperMessageType type, const Bytes& raw) {
            if (type != HelperMessageType::FileChunkRequest) return;
            dispatch_codec::ParsedHelperMessage msg;
            dispatch_codec::ParsedFileChunkRequest req;
            if (!dispatch_codec::ParseHelperMessage(raw, msg) ||
                !dispatch_codec::ParseFileChunkRequest(msg.file_chunk_request_ptr,
                                                       msg.file_chunk_request_len, req)) {
                return;
            }
            const std::string key = req.transfer_id + "|" + req.file_id + "|" + std::to_string(req.offset);
            std::string refusal;
            std::function<void()> announce;
            if (fault == Fault::OneMissing) {
                if (std::stoul(req.file_id) == file_count / 2) {
                    std::lock_guard<std::mutex> lock(pending->mu);
                    if (pending->fault_at == 0) pending->fault_at = NowMs();
                    refusal = "open failed";
                }
            } else if (fault != Fault::None) {
                const std::uint64_t at = std::stoul(req.file_id) * file_size + req.offset;
                std::lock_guard<std::mutex> lock(pending->mu);
                if (pending->fault_at > 0) {
                    ++pending->after;
                } else if (at >= file_count * file_size / 2 || fault == Fault::Missing) {
                    pending->fault_at = NowMs();
                    announce = std::move(pending->announce);
                }
                if (pending->fault_at > 0) {
                    if (fault == Fault::Missing ||
                        (fault == Fault::Outage && NowMs() - pending->fault_at < kOutageMs)) {
                        refusal = "no chunk forwarder installed";
                    } else if (fault == Fault::SourceChanged) {
                        refusal = "peer error: SOURCE_CHANGED: modified";
                    }
                }
            }
            if (announce) announce();
            if (!refusal.empty()) {
                c.Send(dispatch_codec::EncodeFileChunkData(req.transfer_id, req.file_id, req.offset,
                                                           nullptr, 0, true, refusal));
                return;
            }
            {
                std::lock_guard<std::mutex> lock(pending->mu);
                if (!pending->keys.insert(key).second) {
                    c.Send(dispatch_codec::EncodeFileChunkData(req.transfer_id, req.file_id, req.offset,
                                                               nullptr, 0, true, "duplicate request"));
                    return;
                }
            }
            auto answered = [pending, key] {
                std::lock_guard<std::mutex> lock(pending->mu);
                pending->keys.erase(key);
            };
            const Bytes& data = contents->at(std::stoul(req.file_id));
            const std::size_t off = static_cast<std::size_t>(std::min<std::uint64_t>(req.offset, data.size()));
            const std::size_t n = std::min<std::size_t>(req.size, data.size() - off);
            Bytes reply = dispatch_codec::EncodeFileChunkData(req.transfer_id, req.file_id, req.offset,
                                                              data.data() + off, n,
                                                              off + n == data.size(), {});
            if (delayed) {
                delayed->Reply(std::move(reply), answered);
            } else {
                answered();
                c.Send(reply);
            }
        });

        return [=, &c, &app] {
            static int serial = 0;
            const std::string id = "bench-" + std::to_string(++serial);
            const auto announcement = [file_count](const std::string& id, std::size_t size) {
                proto_wire::Writer ann;
                ann.WriteEnumField(proto::kAnnFieldContentType, static_cast<int>(ClipboardContentType::Files));
                ann.WriteStringField(proto::kAnnFieldContentHash, id);
                for (std::size_t f = 0; f < file_count; ++f) {
                    proto_wire::Writer meta;
                    meta.WriteStringField(dispatch_codec::kFMFieldFileId, std::to_string(f));
                    meta.WriteStringField(dispatch_codec::kFMFieldFilename, "f" + std::to_string(f) + ".bin");
                    meta.WriteUint64Field(dispatch_codec::kFMFieldFileSize, size);
                    ann.WriteSubMessageField(proto::kAnnFieldFiles, meta.bytes());
                }
                ann.WriteStringField(proto::kAnnFieldTransferId, id);
                return Envelope(HelperMessageType::AnnounceDelayed, proto::kFieldAnnouncement, ann.take());
            };
            {
                std::lock_guard<std::mutex> lock(pending->mu);
                pending->fault_at = 0;
                pending->after    = 0;
                if (fault == Fault::Repeated) {
                    pending->announce = [&c, message = announcement(id, file_size)] { c.Send(message); };
                } else if (fault == Fault::Replaced) {
                    pending->announce = [&c, message = announcement(id + "-next", file_size + 1)] {
                        c.Send(message);
                    };
                }
            }

            std::vector<Bytes> got(streams * file_count, Bytes(file_size));
            bool taken_over = false;
            const auto take_over = [&](std::size_t at) {
                if (fault != Fault::TakenOver || taken_over || at < file_count * file_size / 2) return;
                taken_over = true;
                app.Copy(CF_UNICODETEXT, {'x', 0, 0, 0});
                c.Expect(HelperMessageType::ClipboardChanged);
                std::lock_guard<std::mutex> lock(pending->mu);
                pending->fault_at = NowMs();
            };

            const double t0 = NowMs();
            c.Send(announcement(id, file_size));
            c.Fence();
            IDataObject* obj = nullptr;
            if (FAILED(::OleGetClipboard(&obj)) || obj == nullptr) Fail("OleGetClipboard");
            bool ok = true;
            for (std::size_t f = 0; f < file_count && ok; ++f) {
                take_over(f * file_size);
                std::vector<STGMEDIUM> media(streams);
                for (STGMEDIUM& sm : media) {
                    FORMATETC fe{static_cast<CLIPFORMAT>(GetCfFileContents()), nullptr, DVASPECT_CONTENT,
                                 static_cast<LONG>(f), TYMED_ISTREAM};
                    ok = ok && SUCCEEDED(obj->GetData(&fe, &sm)) && sm.pstm != nullptr;
                }
                std::vector<std::size_t> pos(streams, 0);
                while (ok && pos.back() < file_size) {
                    take_over(f * file_size + pos[0]);
                    for (std::size_t i = 0; i < streams && ok; ++i) {
                        ULONG n = 0;
                        const ULONG cb = static_cast<ULONG>(std::min<std::size_t>(read_size, file_size - pos[i]));
                        if (cb == 0) continue;
                        ok = SUCCEEDED(media[i].pstm->Read(got[f * streams + i].data() + pos[i], cb, &n)) && n > 0;
                        pos[i] += n;
                    }
                }
                if (!ok && fault == Fault::SourceChanged && media[0].pstm != nullptr) {
                    // Neither the first half nor the rest may be read now.
                    ULONG n = 0;
                    if (FAILED(media[0].pstm->Seek({}, STREAM_SEEK_SET, nullptr)) ||
                        SUCCEEDED(media[0].pstm->Read(got[0].data(), 4096, &n))) {
                        throw std::runtime_error("the stream of a changed file can still be read");
                    }
                }
                for (STGMEDIUM& sm : media) ::ReleaseStgMedium(&sm);
                if (fault == Fault::OneMissing && f == file_count / 2) {
                    std::lock_guard<std::mutex> lock(pending->mu);
                    const double late = NowMs() - pending->fault_at;
                    if (ok) throw std::runtime_error("the missing file was read");
                    if (late > 3'000) {
                        throw std::runtime_error("the file failed only after " + std::to_string(late) + " ms");
                    }
                    got[f] = (*contents)[f];
                    ok = true;
                }
            }
            for (std::size_t f = 0; f < file_count && taken_over; ++f) {
                // Nor does the paste go on with another file.
                FORMATETC fe{static_cast<CLIPFORMAT>(GetCfFileContents()), nullptr, DVASPECT_CONTENT,
                             static_cast<LONG>(f), TYMED_ISTREAM};
                STGMEDIUM sm{};
                if (SUCCEEDED(obj->GetData(&fe, &sm))) {
                    ::ReleaseStgMedium(&sm);
                    throw std::runtime_error("a file can be opened after the clipboard was taken over");
                }
            }
            obj->Release();
            const double ms = NowMs() - t0;
            if (fault == Fault::TakenOver || fault == Fault::SourceChanged || fault == Fault::Missing) {
                std::lock_guard<std::mutex> lock(pending->mu);
                if (ok) throw std::runtime_error("the paste should have failed");
                const double late = NowMs() - pending->fault_at;
                if (late > (fault == Fault::Missing ? 5'000 : 500)) {
                    throw std::runtime_error("the paste failed only after " + std::to_string(late) + " ms");
                }
                // At most the read-ahead that was on its way already.
                if (fault == Fault::SourceChanged && pending->after > 4) {
                    throw std::runtime_error("the changed file was asked for again");
                }
                return ms;
            }
            if (fault != Fault::None && pending->fault_at == 0) {
                throw std::runtime_error("the fault did not happen");
            }
            for (std::size_t i = 0; i < got.size() && ok; ++i) ok = got[i] == (*contents)[i / streams];
            if (!ok) throw std::runtime_error("pasted file contents differ");
            if (fault == Fault::Replaced) {
                // The next paste gets the other files.
                c.Fence();
                FORMATETC fe{static_cast<CLIPFORMAT>(GetCfFileContents()), nullptr, DVASPECT_CONTENT,
                             0, TYMED_ISTREAM};
                STGMEDIUM sm{};
                STATSTG   stat{};
                if (FAILED(::OleGetClipboard(&obj)) || FAILED(obj->GetData(&fe, &sm)) ||
                    FAILED(sm.pstm->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart != file_size + 1) {
                    throw std::runtime_error("the replacement did not reach the clipboard");
                }
                ::ReleaseStgMedium(&sm);
                obj->Release();
            }
            return ms;
        };
    }};
    scenario.check_only = fault != Fault::None;
    return scenario;
}

dispatch_codec::ParsedFileChunkData AskChunk(HelperClient& c, const std::string& transfer_id,
                                             std::uint64_t offset, std::uint32_t size) {
    c.Send(dispatch_codec::EncodeFileChunkRequestOutbound(transfer_id, "0", offset, size));
    const Bytes raw = c.Expect(HelperMessageType::FileChunkData);
    dispatch_codec::ParsedHelperMessage msg;
    dispatch_codec::ParsedFileChunkData d;
    if (!dispatch_codec::ParseHelperMessage(raw, msg) ||
        !dispatch_codec::ParseFileChunkData(msg.file_chunk_data_ptr, msg.file_chunk_data_len, d)) {
        throw std::runtime_error("malformed chunk");
    }
    return d;
}

// Local → remote: the file is rewritten in place, same size, while the parent
// reads it, and copied again. Starting over must be refused until the running
// transfer has been told; then the same transfer id gets the new file.
Scenario FileReadChanged(const char* name) {
    constexpr std::uint32_t chunk = 64 * KiB;
    return {name, 0, 3, [=](HelperClient& c, OtherApp& app) -> Operation {
        auto files = std::make_shared<TempFiles>(L"_changed", 1, 4 * chunk);
        CopyFiles(c, app, *files);
        return [=, &c, &app] {
            static int serial = 0;
            const std::string id = "changed-" + std::to_string(++serial);
            const double t0 = NowMs();
            for (std::uint64_t offset : {0u, chunk}) {
                if (!AskChunk(c, id, offset, chunk).error.empty()) {
                    throw std::runtime_error("unchanged file refused");
                }
            }
            Bytes fresh(4 * chunk);
            FillPattern(fresh.data(), fresh.size(), 0, 99);
            {
                Handle f(::CreateFileW(files->paths()[0].c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, 0, nullptr));
                DWORD wrote = 0;
                if (f.h == INVALID_HANDLE_VALUE ||
                    !::WriteFile(f.h, fresh.data(), static_cast<DWORD>(fresh.size()), &wrote, nullptr)) {
                    Fail("rewrite temp file");
                }
            }
            CopyFiles(c, app, *files);
            for (std::uint64_t offset : {0u, 2 * chunk, 3 * chunk}) {
                const auto d = AskChunk(c, id, offset, chunk);
                if (!proto::IsSourceChanged(d.error) || !d.data.empty()) {
                    throw std::runtime_error("changed file served as if nothing had happened");
                }
            }
            for (std::uint64_t offset = 0; offset < fresh.size(); offset += chunk) {
                const auto d = AskChunk(c, id, offset, chunk);
                if (!d.error.empty() || d.data.size() != chunk ||
                    std::memcmp(d.data.data(), fresh.data() + offset, chunk) != 0) {
                    throw std::runtime_error("a new transfer does not get the new file");
                }
            }
            return NowMs() - t0;
        };
    }, true};
}

// Local → remote: other files are copied while the parent reads the first.
Scenario FileReadCopiedOver(const char* name) {
    constexpr std::uint32_t chunk = 64 * KiB;
    return {name, 0, 3, [=](HelperClient& c, OtherApp& app) -> Operation {
        auto first = std::make_shared<TempFiles>(L"_first", 1, 2 * chunk);
        return [=, &c, &app] {
            static int serial = 0;
            const std::string id = "over-" + std::to_string(++serial);
            const double t0 = NowMs();
            CopyFiles(c, app, *first);
            Bytes want(2 * chunk);
            FillPattern(want.data(), want.size(), 0, 0);
            for (std::uint64_t offset : {0u, chunk}) {
                const auto d = AskChunk(c, id, offset, chunk);
                if (!d.error.empty() || d.data.size() != chunk ||
                    std::memcmp(d.data.data(), want.data() + offset, chunk) != 0) {
                    throw std::runtime_error("the running transfer lost its file");
                }
                if (offset == 0) CopyFiles(c, app, SmallFiles());
            }
            return NowMs() - t0;
        };
    }, true};
}

Scenario FileCopyNotice(const char* name, const TempFiles& (*files)(), int rounds) {
    return {name, 0, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        const TempFiles& f = files();
        return [&] {
            const double t0 = NowMs();
            CopyFiles(c, app, f);
            return NowMs() - t0;
        };
    }};
}

Scenario TextRoundTrip(const char* name, std::size_t len, int rounds) {
    return {name, 0, rounds, [=](HelperClient& c, OtherApp&) -> Operation {
        auto text = std::make_shared<std::string>(len, 'x');
        for (std::size_t i = 0; i < len; ++i) (*text)[i] = static_cast<char>('a' + i % 26);
        return [=, &c] {
            const auto* p = reinterpret_cast<const std::uint8_t*>(text->data());
            const double t0 = NowMs();
            c.Send(SetClipboardMsg(ClipboardContentType::Text, p, len));
            c.Send(GetClipboardMsg());
            const Bytes raw = c.Expect(HelperMessageType::ClipboardContent);
            const double ms = NowMs() - t0;
            const auto d = ClipboardDataOf(raw);
            if (d.payload_len != len || std::memcmp(d.payload_ptr, p, len) != 0) {
                throw std::runtime_error("text round trip differs");
            }
            return ms;
        };
    }};
}

// Local image copy → CLIPBOARD_CHANGED carrying a PNG.
Scenario ImageCopy(const char* name, const TestImage& (*image)(), int rounds) {
    return {name, 0, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        const TestImage& img = image();
        auto reported = std::make_shared<bool>(false);
        return [=, &c, &app, &img] {
            const double t0 = NowMs();
            app.Copy(CF_DIBV5, img.dibv5);
            const Bytes raw = c.Expect(HelperMessageType::ClipboardChanged);
            const double ms = NowMs() - t0;
            const auto d = ClipboardDataOf(raw);
            BgraImage back;
            if (!PngToBgra(d.payload_ptr, d.payload_len, back) || back.pixels != img.bgra.pixels) {
                throw std::runtime_error("copied image differs");
            }
            if (!*reported) {
                std::printf("    [%s: PNG %.0f KiB]\n", name, static_cast<double>(d.payload_len) / 1024.0);
                *reported = true;
            }
            return ms;
        };
    }};
}

Scenario ImageSet(const char* name, const TestImage& (*image)(), int rounds) {
    return {name, 0, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        const TestImage& img = image();
        return [&] {
            const double t0 = NowMs();
            c.Send(SetClipboardMsg(ClipboardContentType::Image, img.png.data(), img.png.size()));
            c.Fence();
            const double ms = NowMs() - t0;
            if (app.Paste(CF_DIBV5) != img.dibv5) throw std::runtime_error("set image differs");
            return ms;
        };
    }};
}

// Remote image pasted locally through delayed rendering, asking for both DIB
// formats like clipboard history does.
Scenario ImagePaste(const char* name, const TestImage& (*image)(), int rounds) {
    return {name, 0, rounds, [=](HelperClient& c, OtherApp& app) -> Operation {
        const TestImage& img = image();
        c.SetRequestHandler([&c, &img](HelperMessageType type, const Bytes& raw) {
            if (type != HelperMessageType::DataRequest) return;
            // DATA_REQUEST{content_hash=1}: echo the hash back with the PNG.
            proto_wire::Reader r(raw);
            std::uint32_t field = 0;
            proto_wire::WireType wire{};
            std::string hash;
            while (!r.eof() && r.ReadTag(field, wire)) {
                const std::uint8_t* p = nullptr;
                std::size_t n = 0;
                if (field == proto::kFieldDataRequest && r.ReadLengthDelim(p, n)) {
                    proto_wire::Reader inner(p, n);
                    if (inner.ReadTag(field, wire) && inner.ReadLengthDelim(p, n)) {
                        hash.assign(reinterpret_cast<const char*>(p), n);
                    }
                } else if (!r.SkipField(wire)) {
                    return;
                }
            }
            proto_wire::Writer w;
            w.WriteStringField(proto::kPDFieldContentHash, hash);
            w.WriteBytesField(proto::kPDFieldData, img.png.data(), img.png.size());
            c.Send(Envelope(HelperMessageType::ProvideData, proto::kFieldProvideData, w.take()));
        });
        return [&] {
            static int serial = 0;
            proto_wire::Writer ann;
            ann.WriteEnumField(proto::kAnnFieldContentType, static_cast<int>(ClipboardContentType::Image));
            ann.WriteStringField(proto::kAnnFieldContentHash, "image-" + std::to_string(++serial));
            c.Send(Envelope(HelperMessageType::AnnounceDelayed, proto::kFieldAnnouncement, ann.take()));
            c.Fence();
            const double t0 = NowMs();
            const Bytes v5  = app.Paste(CF_DIBV5);
            const Bytes dib = app.Paste(CF_DIB);
            const double ms = NowMs() - t0;
            if (v5 != img.dibv5 || dib.size() != sizeof(BITMAPINFOHEADER) + img.bgra.pixels.size()) {
                throw std::runtime_error("pasted image differs");
            }
            return ms;
        };
    }};
}

std::vector<Scenario> AllScenarios() {
    return {
        // Local → remote file contents.
        FileRead("file-read/64MiB/64KiB",        BigFile, 1, 64 * MiB, 64 * KiB, 1, 7),
        FileRead("file-read/64MiB/256KiB",       BigFile, 1, 64 * MiB, 256 * KiB, 1, 9),
        FileRead("file-read/64MiB/1MiB",         BigFile, 1, 64 * MiB, 1 * MiB, 1, 9),
        FileRead("file-read/64MiB/4MiB",         BigFile, 1, 64 * MiB, 4 * MiB, 1, 9),
        FileRead("file-read/64MiB/256KiB/depth4", BigFile, 1, 64 * MiB, 256 * KiB, 4, 9),
        FileRead("file-read/1000x4KiB",          SmallFiles, 1000, 4 * KiB, 256 * KiB, 1, 7),
        // Local file copy → notification.
        FileCopyNotice("file-copy-notice/1",     BigFile, 25),
        FileCopyNotice("file-copy-notice/1000",  SmallFiles, 9),
        // Remote → local virtual-file paste.
        FilePaste("file-paste/32MiB/64KiB",      1, 32 * MiB, 64 * KiB, 0, 7),
        FilePaste("file-paste/32MiB/256KiB",     1, 32 * MiB, 256 * KiB, 0, 9),
        FilePaste("file-paste/32MiB/1MiB",       1, 32 * MiB, 1 * MiB, 0, 9),
        FilePaste("file-paste/200x4KiB",         200, 4 * KiB, 64 * KiB, 0, 7),
        FilePaste("file-paste/8MiB/64KiB/10ms",  1, 8 * MiB, 64 * KiB, 10, 3),
        FilePaste("file-paste/8MiB/256KiB/10ms", 1, 8 * MiB, 256 * KiB, 10, 5),
        FilePaste("file-paste/8MiB/256KiB/10ms/twice", 1, 8 * MiB, 256 * KiB, 10, 3, 2),
        // Interruptions. Part of the time is the fault itself.
        FilePaste("file-paste/8MiB/256KiB/outage",      1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::Outage),
        FilePaste("file-paste/8MiB/256KiB/10ms/outage/twice", 1, 8 * MiB, 256 * KiB, 10, 3, 2, Fault::Outage),
        FilePaste("file-paste/8MiB/256KiB/reannounced", 1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::Repeated),
        FilePaste("file-paste/8MiB/256KiB/replaced",    1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::Replaced),
        FilePaste("file-paste/8MiB/256KiB/taken-over",  1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::TakenOver),
        FilePaste("file-paste/3x1MiB/256KiB/taken-over",  3, 1 * MiB, 256 * KiB, 0, 3, 1, Fault::TakenOver),
        // After the second file is complete, before the third is opened.
        FilePaste("file-paste/4x1MiB/256KiB/taken-over",  4, 1 * MiB, 256 * KiB, 0, 3, 1, Fault::TakenOver),
        FilePaste("file-paste/200x4KiB/outage",         200, 4 * KiB, 64 * KiB, 0, 3, 1, Fault::Outage),
        FilePaste("file-paste/200x4KiB/one-missing",    200, 4 * KiB, 64 * KiB, 0, 3, 1, Fault::OneMissing),
        FilePaste("file-paste/8MiB/256KiB/source-changed", 1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::SourceChanged),
        FilePaste("file-paste/8MiB/256KiB/missing",     1, 8 * MiB, 256 * KiB, 0, 3, 1, Fault::Missing),
        FileReadChanged("file-read/source-changed"),
        FileReadCopiedOver("file-read/copied-over"),
        // Text and images.
        TextRoundTrip("text/1KiB", 1 * KiB, 41),
        TextRoundTrip("text/4MiB", 4 * MiB, 11),
        ImageCopy("image-copy/1080p", Image1080p, 7),
        ImageCopy("image-copy/4K",    Image4K, 5),
        ImageSet("image-set/4K",      Image4K, 5),
        ImagePaste("image-paste/4K",  Image4K, 5),
    };
}

// ─── Runner ───────────────────────────────────────────────────────────────

struct Result {
    double median{0};
    double best{0};
    double p90{0};
    Usage  usage;   // CPU per operation, peak commit
};

Result Summarize(std::vector<double> samples, Usage usage) {
    std::sort(samples.begin(), samples.end());
    Result r;
    r.median = samples[samples.size() / 2];
    r.best   = samples.front();
    r.p90    = samples[std::min(samples.size() - 1, samples.size() * 9 / 10)];
    r.usage  = usage;
    return r;
}

// One result per helper build. Rounds alternate between the builds, each
// against a helper process that stays up for the whole scenario.
std::vector<Result> RunScenario(const Scenario& s, const std::vector<std::wstring>& exes,
                                bool smoke) {
    const std::size_t n = exes.size();
    std::vector<std::vector<double>> samples(n);
    std::vector<Usage> usage(n);
    const int blocks = smoke ? 1 : 2;  // fresh process per block evens out ordering
    for (int block = 0; block < blocks; ++block) {
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t i = (block % 2 == 0) ? k : n - 1 - k;
            // Only one helper at a time: each one reacts to every clipboard
            // change on the shared window station.
            OtherApp app;
            HelperClient client(exes[i]);
            Operation op = s.prepare(client, app);
            if (!smoke) op();  // warm-up
            client.DropInbox();
            const double cpu0 = client.GetUsage().cpu_ms;
            const int rounds = smoke ? 1 : (s.rounds + 1) / blocks;
            for (int r = 0; r < rounds; ++r) samples[i].push_back(op());
            const Usage u = client.GetUsage();
            usage[i].cpu_ms += (u.cpu_ms - cpu0) / (rounds * blocks);
            usage[i].peak_mib = std::max(usage[i].peak_mib, u.peak_mib);
        }
    }
    std::vector<Result> out;
    for (std::size_t i = 0; i < n; ++i) out.push_back(Summarize(samples[i], usage[i]));
    return out;
}

void PrintResult(const char* label, const Scenario& s, const Result& r) {
    char cpu[32] = "<1 tick";
    if (r.usage.cpu_ms >= kCpuTickMs) std::snprintf(cpu, sizeof(cpu), "%7.2f ms", r.usage.cpu_ms);
    std::printf("  %-9s %9.2f ms  best %8.2f  p90 %8.2f  cpu %10s  peak %4.0f MiB",
                label, r.median, r.best, r.p90, cpu, r.usage.peak_mib);
    if (s.bytes > 0) {
        std::printf("  %7.0f MiB/s", static_cast<double>(s.bytes) / static_cast<double>(MiB) /
                                         (r.median / 1000.0));
    }
    std::printf("\n");
}

struct ComGuard {
    ~ComGuard() {
        ResetWicFactoryForThread();
        ::OleUninitialize();
    }
};

int Run(int argc, wchar_t** argv) {
    std::wstring helper, baseline, filter;
    double max_regression = -1;
    bool list = false, smoke = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--list") { list = true; continue; }
        if (a == L"--smoke") { smoke = true; continue; }
        if (i + 1 >= argc) throw std::runtime_error("missing value for the last option");
        const wchar_t* v = argv[++i];
        if (a == L"--helper") helper = v;
        else if (a == L"--baseline") baseline = v;
        else if (a == L"--filter") filter = v;
        else if (a == L"--max-regression") max_regression = std::wcstod(v, nullptr);
        else throw std::runtime_error("unknown option");
    }
    const auto scenarios = AllScenarios();
    if (list) {
        for (const auto& s : scenarios) std::printf("%s\n", s.name.c_str());
        return 0;
    }
    if (helper.empty()) throw std::runtime_error("--helper <exe> is required");
    if (max_regression >= 0 && baseline.empty()) {
        throw std::runtime_error("--max-regression needs --baseline");
    }
    if (max_regression >= 0 && smoke) {
        throw std::runtime_error("--smoke runs one cold round, --max-regression cannot judge that");
    }

    // Keeps other work on the machine from dominating the numbers.
    ::SetPriorityClass(::GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    EnterPrivateWindowStation();
    if (FAILED(::OleInitialize(nullptr))) Fail("OleInitialize");
    // The latency scenarios sleep for 10 ms; the default tick is 15.6 ms.
    ::timeBeginPeriod(1);
    ComGuard com;

    std::vector<std::wstring> exes{helper};
    if (!baseline.empty()) exes.push_back(baseline);

    int ran = 0, failed = 0, regressed = 0;
    for (const auto& s : scenarios) {
        if (!filter.empty() && Utf8ToWide(s.name).find(filter) == std::wstring::npos) continue;
        ++ran;
        std::printf("%s\n", s.name.c_str());
        try {
            const auto r = RunScenario(s, s.check_only ? std::vector<std::wstring>{helper} : exes, smoke);
            if (r.size() == 2) PrintResult("baseline", s, r[1]);
            PrintResult("helper", s, r[0]);
            if (s.check_only && exes.size() == 2) std::printf("  check of the new build only, not compared\n");
            if (r.size() == 2) {
                const double pct  = (r[0].median / r[1].median - 1.0) * 100.0;
                const double best = (r[0].best / r[1].best - 1.0) * 100.0;
                const bool bad = max_regression >= 0 &&
                                 pct > max_regression && best > max_regression &&
                                 r[0].median - r[1].median > kNoiseFloorMs;
                std::printf("  median %+.1f%%  best %+.1f%%%s\n", pct, best,
                            bad ? "  REGRESSION" : "");
                if (bad) ++regressed;
            }
        } catch (const std::exception& e) {
            std::printf("  FAILED: %s\n", e.what());
            ++failed;
        }
        std::fflush(stdout);
    }
    if (ran == 0) throw std::runtime_error("no scenario matches --filter");
    std::printf("\n%d scenarios, %d failed, %d regressed\n", ran, failed, regressed);
    return (failed > 0 || regressed > 0) ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "helper_bench: %s\n", e.what());
        return 2;
    }
}
