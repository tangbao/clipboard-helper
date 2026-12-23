// helper_bench — end-to-end benchmark for the Linux clipboard-helper.
//
//   helper_bench [--baseline <helper_bench built from older sources>]
//                [--filter file] [--max-regression 25] [--smoke] [--list]
//
// The real executable exits without a display, and with one it only reports
// files another application copied, so a headless CI machine cannot drive it.
// Instead this program starts itself again as `--serve <socket>`: the real
// SocketServer + Dispatcher + image code in a process of their own, with the
// clipboard backend replaced by commands on stdin. Everything between "the
// backend saw a copy" and the parent's socket is production code; the Wayland
// and X11 transfers are not covered.
//
// With --baseline every round alternates between two such processes, so slow
// drift in machine load hits both sides. The baseline is this same file
// compiled against other sources (CH_BENCH_SOURCE_DIR in CMakeLists.txt), so
// only interfaces that already existed there may be used below.
// --max-regression makes the process exit 1 when a scenario is slower than the
// baseline by more than that percentage in both its median and its best round,
// and by more than kNoiseFloorMs.
//
// Every scenario checks the bytes it receives: a fast wrong answer fails.
// --smoke runs each one once, for those checks alone.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <QBuffer>
#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QImage>

#include <webp/encode.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "clipboard_manager.h"
#include "dispatch.h"
#include "image_encode.h"
#include "proto_wire.h"
#include "socket_server.h"
#include "uri_list_format.h"
#include "webp_decode.h"
#include "wire_decode.h"

namespace ch = leviathan::clipboard_helper;
namespace fs = std::filesystem;
namespace wt = wiretest;
using Bytes  = std::vector<std::uint8_t>;

namespace {

constexpr std::size_t KiB = 1024;
constexpr std::size_t MiB = 1024 * KiB;

constexpr int    kTimeoutSec   = 30;
constexpr double kNoiseFloorMs = 0.5;

// Message types wire_decode.h has no name for (Proto/clipboard_helper.proto).
constexpr int kGetClipboard = 4, kClipboardContent = 12;

[[noreturn]] void Fail(const std::string& what) { throw std::runtime_error(what); }

[[noreturn]] void FailErrno(const std::string& what) {
    const int err = errno;
    Fail(what + ": " + std::strerror(err));
}

double NowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

Bytes ReadWholeFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) Fail("cannot read " + path);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

void WriteWholeFile(const std::string& path, const void* data, std::size_t len) {
    std::ofstream out(path, std::ios::binary);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(len));
    out.close();
    if (!out) Fail("cannot write " + path);
}

// ─── Server side (--serve) ────────────────────────────────────────────────

// Stands in for the Wayland / X11 backend and does the same work around the
// Dispatcher: decode a uri-list, turn a copied image into PNG.
class BenchClipboard : public ch::ClipboardManager {
public:
    void SetClipboardText(const std::string& utf8) override {
        std::lock_guard<std::mutex> g(mu_);
        text_ = utf8;
    }
    std::optional<std::string> GetClipboardText() override {
        std::lock_guard<std::mutex> g(mu_);
        return text_;
    }
    // What a local paste of a remote image costs. The PNG goes back to the
    // benchmark as a local copy so it can be timed and checked.
    void SetClipboardImage(const Bytes& webp) override {
        const auto dec = ch::webp_decode::DecodeWebP(webp.data(), webp.size());
        if (!dec.ok()) return;
        const auto png = ch::image_encode::QImageToPng(
            QImage(dec.rgba.data(), dec.width, dec.height, QImage::Format_RGBA8888));
        if (png && image_cb_) image_cb_(*png);
    }
    void AnnounceDelayedText(const std::string&) override {}
    void AnnounceDelayedImage(const std::string&) override {}
    void AnnounceDelayedFiles(const std::string&) override {}
    void ProvideData(const std::string&, const Bytes&) override {}
    void SetOnClipboardChanged(std::function<void(const std::string&)>) override {}
    void SetOnDataRequest(std::function<void(const std::string&)>) override {}
    void SetOnFilesChanged(std::function<void(const std::vector<std::string>&)> cb) override {
        files_cb_ = std::move(cb);
    }
    void SetOnImageChanged(std::function<void(const Bytes&)> cb) override {
        image_cb_ = std::move(cb);
    }

    void CopyFiles(const Bytes& uri_list) {
        const auto paths = ch::uri_list::ParseLocalFileUriList(std::string_view(
            reinterpret_cast<const char*>(uri_list.data()), uri_list.size()));
        if (paths) files_cb_(*paths);
    }
    void CopyImage(const std::string& mime, const Bytes& bytes) {
        const auto png = ch::image_encode::ToPng(bytes.data(), bytes.size(), mime);
        if (png) image_cb_(*png);
    }

private:
    std::mutex                                           mu_;
    std::optional<std::string>                           text_;
    std::function<void(const std::vector<std::string>&)> files_cb_;
    std::function<void(const Bytes&)>                    image_cb_;
};

int Serve(const std::string& socket_path) {
    BenchClipboard   clipboard;
    ch::SocketServer server;
    ch::Dispatcher   dispatcher(&clipboard, &server, [] {});
    dispatcher.Attach();
    if (!server.Start(
            socket_path, [&](const Bytes& frame) { return dispatcher.Handle(frame); },
            [&] { return dispatcher.OnConnect(); })) {
        return 1;
    }
    // "files <uri-list file>" or "image <mime> <file>". Inputs are cached so
    // that only the first round pays for reading them.
    std::map<std::string, Bytes> inputs;
    std::string                  line;
    while (std::getline(std::cin, line)) {
        std::istringstream words(line);
        std::string        what, mime, path;
        words >> what;
        if (what == "image") words >> mime;
        words >> path;
        if (inputs.count(path) == 0) inputs[path] = ReadWholeFile(path);
        if (what == "image") {
            clipboard.CopyImage(mime, inputs[path]);
        } else {
            clipboard.CopyFiles(inputs[path]);
        }
    }
    server.Stop();
    dispatcher.Detach();
    return 0;
}

// ─── Test data ────────────────────────────────────────────────────────────

class TempDir {
public:
    TempDir() {
        std::string tmpl = (fs::temp_directory_path() / "helper-bench-XXXXXX").string();
        if (::mkdtemp(tmpl.data()) == nullptr) FailErrno("mkdtemp");
        path_ = tmpl;
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::string& path() const { return path_; }

private:
    std::string path_;
};

const std::string& Tmp() {
    static TempDir dir;
    return dir.path();
}

struct FileSet {
    std::vector<std::string> paths;
    std::vector<Bytes>       contents;
    std::string              uri_list;  // path of a text/uri-list naming them
};

FileSet MakeFiles(const std::string& name, std::size_t count, std::size_t size) {
    FileSet     s;
    std::string uris;
    const auto  dir = Tmp() + "/" + name;
    fs::create_directories(dir);
    for (std::size_t f = 0; f < count; ++f) {
        // Not periodic in any chunk size, and different in every file.
        Bytes         data(size);
        std::uint64_t x = 0x9E3779B97F4A7C15ull * (f + 1);
        for (auto& b : data) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            b = static_cast<std::uint8_t>(x);
        }
        s.paths.push_back(dir + "/f" + std::to_string(f) + ".bin");
        WriteWholeFile(s.paths.back(), data.data(), data.size());
        s.contents.push_back(std::move(data));
        uris += "file://" + s.paths.back() + "\r\n";
    }
    s.uri_list = dir + ".uris";
    WriteWholeFile(s.uri_list, uris.data(), uris.size());
    return s;
}

// The odd size makes the last chunk a short one.
const FileSet& BigFile() {
    static const FileSet s = MakeFiles("big", 1, 64 * MiB + 123);
    return s;
}

const FileSet& SmallFiles() {
    static const FileSet s = MakeFiles("small", 1000, 4 * KiB);
    return s;
}

struct TestImage {
    QImage      rgba;
    Bytes       webp;  // lossless
    std::string bmp_path, png_path, webp_path;
};

std::string SaveAs(const QImage& image, const char* fmt, const std::string& path) {
    if (!image.save(QString::fromStdString(path), fmt)) Fail("cannot write " + path);
    return path;
}

Bytes EncodeWebp(const QImage& image) {
    WebPConfig  config;
    WebPPicture pic;
    if (!WebPConfigInit(&config) || !WebPPictureInit(&pic)) Fail("libwebp version mismatch");
    // Fastest lossless preset; encoding is setup, not part of any timing.
    if (!WebPConfigLosslessPreset(&config, 0)) Fail("WebPConfigLosslessPreset");
    pic.use_argb = 1;
    pic.width    = image.width();
    pic.height   = image.height();
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer     = WebPMemoryWrite;
    pic.custom_ptr = &writer;
    Bytes out;
    if (WebPPictureImportRGBA(&pic, image.constBits(), static_cast<int>(image.bytesPerLine())) &&
        WebPEncode(&config, &pic)) {
        out.assign(writer.mem, writer.mem + writer.size);
    }
    WebPPictureFree(&pic);
    WebPMemoryWriterClear(&writer);
    if (out.empty()) Fail("WebP encoding failed");
    return out;
}

// Gradients with a little noise: compresses like a screenshot with a photo in
// it, and stays under the 16 MiB frame cap at 4K.
TestImage MakeImage(const std::string& name, int width, int height) {
    TestImage     t;
    std::uint32_t noise = 1;
    t.rgba = QImage(width, height, QImage::Format_RGBA8888);
    for (int y = 0; y < height; ++y) {
        std::uint8_t* p = t.rgba.scanLine(y);
        for (int x = 0; x < width; ++x, p += 4) {
            noise = noise * 1664525u + 1013904223u;
            p[0]  = static_cast<std::uint8_t>(x * 255 / width);
            p[1]  = static_cast<std::uint8_t>((y * 255 / height) ^ ((noise >> 30) & 1));
            p[2]  = static_cast<std::uint8_t>((x / 64 + y / 64) % 2 == 0 ? 40 : 200);
            p[3]  = 0xFF;
        }
    }
    const std::string base = Tmp() + "/" + name;
    t.webp      = EncodeWebp(t.rgba);
    t.webp_path = base + ".webp";
    WriteWholeFile(t.webp_path, t.webp.data(), t.webp.size());
    t.bmp_path = SaveAs(t.rgba, "BMP", base + ".bmp");
    t.png_path = SaveAs(t.rgba, "PNG", base + ".png");
    return t;
}

const TestImage& Image1080p() {
    static const TestImage t = MakeImage("1080p", 1920, 1080);
    return t;
}

const TestImage& Image4K() {
    static const TestImage t = MakeImage("4k", 3840, 2160);
    return t;
}

// ─── Client: one helper process and its socket ────────────────────────────

struct Usage {
    double cpu_ms{0};
    double peak_mib{0};
};

class Helper {
public:
    explicit Helper(const std::string& exe) : exe_(exe) {
        static int        serial = 0;
        const std::string path   = Tmp() + "/s" + std::to_string(++serial);

        int in[2];
        if (::pipe2(in, O_CLOEXEC) != 0) FailErrno("pipe2");
        pid_ = ::fork();
        if (pid_ < 0) {
            const int err = errno;
            ::close(in[0]);
            ::close(in[1]);
            errno = err;
            FailErrno("fork");
        }
        if (pid_ == 0) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            ::dup2(in[0], STDIN_FILENO);
            // The per-copy log lines would drown the results. A file, because
            // writing them is part of what the helper does.
            const int log = ::open((path + ".log").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (log >= 0) ::dup2(log, STDERR_FILENO);
            ::execl(exe.c_str(), exe.c_str(), "--serve", path.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(in[0]);
        commands_ = in[1];
        try {
            Connect(exe, path);
            Expect(wt::kReady);
        } catch (...) {
            Shutdown();
            throw;
        }
    }

    ~Helper() { Shutdown(); }

    Helper(const Helper&)            = delete;
    Helper& operator=(const Helper&) = delete;

    const std::string& exe() const { return exe_; }

    void Command(const std::string& line) {
        const std::string s = line + "\n";
        if (::write(commands_, s.data(), s.size()) != static_cast<ssize_t>(s.size())) {
            FailErrno("helper command");
        }
    }

    void Send(const Bytes& payload) {
        const auto n = static_cast<std::uint32_t>(payload.size());
        const std::uint8_t header[4] = {
            static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
            static_cast<std::uint8_t>(n >> 16), static_cast<std::uint8_t>(n >> 24)};
        SendAll(header, sizeof(header));
        SendAll(payload.data(), payload.size());
    }

    // `out` keeps its memory between rounds, so the reader's page faults do
    // not end up in the measurement.
    void ReadFrame(Bytes& out) {
        std::uint8_t h[4];
        ReadAll(h, sizeof(h));
        const std::uint32_t n = static_cast<std::uint32_t>(h[0]) |
                                (static_cast<std::uint32_t>(h[1]) << 8) |
                                (static_cast<std::uint32_t>(h[2]) << 16) |
                                (static_cast<std::uint32_t>(h[3]) << 24);
        if (n > ch::SocketServer::kMaxFrameSize) Fail("frame over the size cap");
        out.resize(n);
        ReadAll(out.data(), n);
    }

    // Reads the start of a reply and drops the connection.
    void HangUpMidFrame() {
        std::uint8_t some[1000];
        ReadAll(some, sizeof(some));
        ::close(fd_);
        fd_ = -1;
    }

    wt::Frame Expect(int type) {
        Bytes raw;
        ReadFrame(raw);
        return Check(raw, type);
    }

    static wt::Frame Check(const Bytes& raw, int type) {
        wt::Frame f = wt::Decode(raw);
        if (!f.ok) Fail("malformed frame");
        if (f.type != type) {
            Fail("expected message type " + std::to_string(type) + ", got " +
                 std::to_string(f.type) + " " + f.error_message);
        }
        return f;
    }

    Usage GetUsage() const {
        Usage     u;
        clockid_t clock{};
        timespec  t{};
        if (::clock_getcpuclockid(pid_, &clock) == 0 && ::clock_gettime(clock, &t) == 0) {
            u.cpu_ms = static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
        }
        std::ifstream status("/proc/" + std::to_string(pid_) + "/status");
        for (std::string line; std::getline(status, line);) {
            if (line.rfind("VmHWM:", 0) == 0) u.peak_mib = std::atof(line.c_str() + 6) / 1024.0;
        }
        return u;
    }

private:
    void Connect(const std::string& exe, const std::string& path) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof(addr.sun_path)) Fail("TMPDIR is too long for a socket path");
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        for (const double deadline = NowMs() + 10'000;;) {
            fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd_ < 0) FailErrno("socket");
            if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) break;
            ::close(fd_);
            fd_ = -1;
            if (::waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                Fail("cannot start " + exe);
            }
            if (NowMs() > deadline) Fail("timed out connecting to " + exe);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        // A lost reply must fail the run, not hang it.
        const timeval timeout{kTimeoutSec, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    }

    void SendAll(const std::uint8_t* p, std::size_t len) {
        while (len > 0) {
            const ssize_t n = ::send(fd_, p, len, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) FailErrno("socket write");
            p += n;
            len -= static_cast<std::size_t>(n);
        }
    }

    void ReadAll(std::uint8_t* p, std::size_t len) {
        while (len > 0) {
            const ssize_t n = ::read(fd_, p, len);
            if (n < 0 && errno == EINTR) continue;
            if (n == 0) Fail("helper closed the socket");
            if (n < 0) FailErrno("socket read");
            p += n;
            len -= static_cast<std::size_t>(n);
        }
    }

    void Shutdown() {
        if (fd_ >= 0) ::close(fd_);
        if (commands_ >= 0) ::close(commands_);
        fd_ = commands_ = -1;
        if (pid_ < 0) return;
        // Stdin EOF ends the process; don't let a stuck one block us.
        for (int i = 0; i < 500; ++i) {
            if (::waitpid(pid_, nullptr, WNOHANG) != 0) {
                pid_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }

    std::string exe_;
    pid_t pid_{-1};
    int   commands_{-1};
    int   fd_{-1};
};

// ─── Scenarios ────────────────────────────────────────────────────────────

// Runs one round and returns the elapsed milliseconds.
using Operation = std::function<double()>;

struct Scenario {
    std::string                       name;
    std::size_t                       bytes;  // for MiB/s; 0 = no throughput
    int                               rounds;
    std::function<Operation(Helper&)> prepare;
    // For behaviour a baseline may predate: only run with --smoke, never timed.
    bool check_only{false};
};

double CopyFiles(Helper& h, const FileSet& files) {
    const double t0 = NowMs();
    h.Command("files " + files.uri_list);
    Bytes raw;
    h.ReadFrame(raw);
    const double ms = NowMs() - t0;

    const auto f  = Helper::Check(raw, wt::kChanged);
    bool       ok = f.content_type == wt::kFiles && f.files.size() == files.paths.size();
    for (std::size_t i = 0; ok && i < f.files.size(); ++i) {
        ok = f.files[i].file_id == std::to_string(i) && f.files[i].relative_path == files.paths[i] &&
             f.files[i].file_size == files.contents[i].size();
    }
    if (!ok) Fail("wrong file list");
    return ms;
}

Scenario FileCopyNotice(const char* name, const FileSet& (*files)(), int rounds) {
    return {name, 0, rounds, [=](Helper& h) -> Operation {
        const FileSet& f = files();
        return [&h, &f] { return CopyFiles(h, f); };
    }};
}

// The parent downloads every file of a local copy, `depth` requests at a time.
Scenario FileRead(const char* name, const FileSet& (*files)(), std::size_t total,
                  std::uint32_t chunk, std::size_t depth, int rounds) {
    return {name, total, rounds, [=](Helper& h) -> Operation {
        const FileSet& f = files();
        CopyFiles(h, f);
        struct Part {
            std::size_t file, offset;
        };
        auto plan     = std::make_shared<std::vector<Part>>();
        auto requests = std::make_shared<std::vector<Bytes>>();
        for (std::size_t i = 0; i < f.contents.size(); ++i) {
            for (std::size_t off = 0; off < f.contents[i].size(); off += chunk) {
                plan->push_back({i, off});
                requests->push_back(wt::ChunkRequest("bench", std::to_string(i), off, chunk));
            }
        }
        auto replies = std::make_shared<std::vector<Bytes>>(plan->size());
        return [=, &h, &f] {
            const double t0   = NowMs();
            std::size_t  sent = 0;
            for (std::size_t got = 0; got < plan->size(); ++got) {
                while (sent < plan->size() && sent < got + depth) h.Send((*requests)[sent++]);
                h.ReadFrame((*replies)[got]);
            }
            const double ms = NowMs() - t0;

            for (std::size_t i = 0; i < plan->size(); ++i) {
                const Part&       p    = (*plan)[i];
                const Bytes&      want = f.contents[p.file];
                const std::size_t n    = std::min<std::size_t>(chunk, want.size() - p.offset);
                const auto        c    = Helper::Check((*replies)[i], wt::kChunkData);
                if (!c.error.empty() || c.file_id != std::to_string(p.file) ||
                    c.offset != p.offset || c.is_last != (p.offset + n == want.size()) ||
                    c.data.size() != n ||
                    std::memcmp(c.data.data(), want.data() + p.offset, n) != 0) {
                    Fail("wrong file chunk");
                }
            }
            return ms;
        };
    }};
}

wt::Frame Chunk(Helper& h, std::size_t offset, std::uint32_t size) {
    h.Send(wt::ChunkRequest("bench", "0", offset, size));
    return h.Expect(wt::kChunkData);
}

// The connection breaks in the middle of a chunk. The next helper process is
// told about the same copy and continues at the last complete offset.
Scenario FileResume(const char* name, const FileSet& (*files)(), std::size_t total,
                    std::uint32_t chunk, int rounds) {
    return {name, total, rounds, [=](Helper& h) -> Operation {
        const FileSet&    f   = files();
        const std::string exe = h.exe();
        return [=, &f] {
            const Bytes& want = f.contents[0];
            Bytes        got;
            got.reserve(want.size());
            const double t0 = NowMs();
            for (const bool interrupted : {true, false}) {
                Helper part(exe);
                CopyFiles(part, f);
                while (got.size() < (interrupted ? want.size() / 2 : want.size())) {
                    const auto c = Chunk(part, got.size(), chunk);
                    if (!c.error.empty() || c.data.empty()) Fail("resume failed: " + c.error);
                    got.insert(got.end(), c.data.begin(), c.data.end());
                }
                if (interrupted) {
                    part.Send(wt::ChunkRequest("bench", "0", got.size(), chunk));
                    part.HangUpMidFrame();
                }
            }
            const double ms = NowMs() - t0;
            if (got != want) Fail("resumed file differs");
            return ms;
        };
    }};
}

// The source is edited while it is being sent: the transfer is cancelled, and
// a new one gets the new contents.
Scenario FileChangedDuringTransfer(const char* name) {
    Scenario s{name, 0, 1, [](Helper& h) -> Operation {
        return [&h] {
            FileSet f = MakeFiles("edited", 1, 100'000);
            CopyFiles(h, f);
            if (!Chunk(h, 0, 1000).error.empty()) Fail("transfer did not start");
            // Same size, and a time stamp that cannot be the old one.
            for (auto& b : f.contents[0]) b = static_cast<std::uint8_t>(b ^ 0xFF);
            WriteWholeFile(f.paths[0], f.contents[0].data(), f.contents[0].size());
            fs::last_write_time(f.paths[0],
                                fs::last_write_time(f.paths[0]) + std::chrono::seconds(2));

            const auto c = Chunk(h, 1000, 1000);
            if (c.error.rfind("SOURCE_CHANGED", 0) != 0 || !c.data.empty() || !c.is_last) {
                Fail("edited file was served: " + c.error);
            }
            const auto again = Chunk(h, 0, 1 * MiB);
            if (!again.error.empty() ||
                !std::equal(again.data.begin(), again.data.end(), f.contents[0].begin(),
                            f.contents[0].end(),
                            [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; })) {
                Fail("new transfer of the edited file is wrong");
            }
            return 0.0;
        };
    }};
    s.check_only = true;
    return s;
}

Scenario TextRoundTrip(const char* name, std::size_t len, int rounds) {
    return {name, 0, rounds, [=](Helper& h) -> Operation {
        std::string text(len, 'x');
        for (std::size_t i = 0; i < len; ++i) text[i] = static_cast<char>('a' + i % 26);
        const Bytes set = wt::SetClipboardText(text);
        const Bytes get = wt::Envelope(kGetClipboard);
        return [=, &h] {
            const double t0 = NowMs();
            h.Send(set);
            h.Send(get);
            Bytes raw;
            h.ReadFrame(raw);
            const double ms = NowMs() - t0;
            if (Helper::Check(raw, kClipboardContent).payload != text) Fail("text differs");
            return ms;
        };
    }};
}

void CheckReportedImage(const Bytes& raw, const QImage& want) {
    const auto       f = Helper::Check(raw, wt::kChanged);
    const QByteArray png =
        QByteArray::fromRawData(f.payload.data(), static_cast<qsizetype>(f.payload.size()));
    const auto hash = QCryptographicHash::hash(png, QCryptographicHash::Sha256).toHex();
    if (f.content_type != wt::kImage || f.content_hash != hash.toStdString()) {
        Fail("wrong image frame");
    }
    const QImage got = QImage::fromData(png, "PNG").convertToFormat(QImage::Format_RGBA8888);
    if (got.size() != want.size() || got != want) Fail("image differs");
}

// Local image copy → CLIPBOARD_CHANGED carrying a PNG.
Scenario ImageCopy(const char* name, const TestImage& (*image)(), const char* mime,
                   std::string TestImage::*path, int rounds) {
    return {name, 0, rounds, [=](Helper& h) -> Operation {
        const TestImage&  img     = image();
        const std::string command = std::string("image ") + mime + " " + img.*path;
        return [&h, &img, command] {
            const double t0 = NowMs();
            h.Command(command);
            Bytes raw;
            h.ReadFrame(raw);
            const double ms = NowMs() - t0;
            CheckReportedImage(raw, img.rgba);
            return ms;
        };
    }};
}

// Remote WebP image decoded and re-encoded as PNG, as a local paste does.
Scenario ImageSet(const char* name, const TestImage& (*image)(), int rounds) {
    return {name, 0, rounds, [=](Helper& h) -> Operation {
        const TestImage& img = image();
        const Bytes      set = wt::SetClipboardImage(img.webp);
        return [&h, &img, set] {
            const double t0 = NowMs();
            h.Send(set);
            Bytes raw;
            h.ReadFrame(raw);
            const double ms = NowMs() - t0;
            CheckReportedImage(raw, img.rgba);
            return ms;
        };
    }};
}

std::vector<Scenario> AllScenarios() {
    constexpr std::size_t big   = 64 * MiB + 123;
    constexpr std::size_t small = 1000 * 4 * KiB;
    return {
        // Local file copy → notification.
        FileCopyNotice("file-copy-notice/1",      BigFile, 51),
        FileCopyNotice("file-copy-notice/1000",   SmallFiles, 25),
        // Local → remote file contents.
        FileRead("file-read/64MiB/64KiB",         BigFile, big, 64 * KiB, 1, 9),
        FileRead("file-read/64MiB/256KiB",        BigFile, big, 256 * KiB, 1, 9),
        FileRead("file-read/64MiB/1MiB",          BigFile, big, 1 * MiB, 1, 9),
        FileRead("file-read/64MiB/4MiB",          BigFile, big, 4 * MiB, 1, 9),
        FileRead("file-read/64MiB/64KiB/depth4",  BigFile, big, 64 * KiB, 4, 9),
        FileRead("file-read/64MiB/256KiB/depth4", BigFile, big, 256 * KiB, 4, 9),
        FileRead("file-read/64MiB/4MiB/depth4",   BigFile, big, 4 * MiB, 4, 9),
        FileRead("file-read/1000x4KiB",           SmallFiles, small, 256 * KiB, 1, 25),
        FileRead("file-read/1000x4KiB/depth4",    SmallFiles, small, 256 * KiB, 4, 25),
        // Interruptions.
        FileResume("file-resume/64MiB/1MiB",      BigFile, big, 1 * MiB, 3),
        FileChangedDuringTransfer("file-changed-during-transfer"),
        // Text and images.
        TextRoundTrip("text/1KiB", 1 * KiB, 101),
        TextRoundTrip("text/4MiB", 4 * MiB, 15),
        ImageCopy("image-copy/4K/png",    Image4K, "image/png", &TestImage::png_path, 11),
        ImageCopy("image-copy/1080p/bmp", Image1080p, "image/bmp", &TestImage::bmp_path, 7),
        ImageCopy("image-copy/4K/webp",   Image4K, "image/webp", &TestImage::webp_path, 3),
        ImageSet("image-set/4K",          Image4K, 3),
    };
}

// ─── Runner ───────────────────────────────────────────────────────────────

struct Result {
    double median{0};
    double best{0};
    double p90{0};
    Usage  usage;  // CPU per round, peak resident set
};

// One result per executable. The processes stay up for the whole scenario and
// take turns, swapping who goes first.
std::vector<Result> RunScenario(const Scenario& s, const std::vector<std::string>& exes,
                                bool smoke) {
    struct Side {
        std::unique_ptr<Helper> helper;
        Operation               op;
        std::vector<double>     samples;
        double                  cpu0{0};
    };
    std::vector<Side> sides(exes.size());
    for (std::size_t i = 0; i < exes.size(); ++i) {
        sides[i].helper = std::make_unique<Helper>(exes[i]);
        sides[i].op     = s.prepare(*sides[i].helper);
        if (!smoke) sides[i].op();  // warm-up
        sides[i].cpu0 = sides[i].helper->GetUsage().cpu_ms;
    }
    const int rounds = smoke ? 1 : s.rounds;
    for (int r = 0; r < rounds; ++r) {
        for (std::size_t k = 0; k < sides.size(); ++k) {
            Side& side = sides[r % 2 == 0 ? k : sides.size() - 1 - k];
            side.samples.push_back(side.op());
        }
    }
    std::vector<Result> out;
    for (Side& side : sides) {
        auto& v = side.samples;
        std::sort(v.begin(), v.end());
        Result res;
        res.median       = v[v.size() / 2];
        res.best         = v.front();
        res.p90          = v[std::min(v.size() - 1, v.size() * 9 / 10)];
        res.usage        = side.helper->GetUsage();
        res.usage.cpu_ms = (res.usage.cpu_ms - side.cpu0) / rounds;
        out.push_back(res);
    }
    return out;
}

void PrintResult(const char* label, const Scenario& s, const Result& r) {
    std::printf("  %-9s %9.3f ms  best %8.3f  p90 %8.3f  cpu %8.3f ms  peak %4.0f MiB",
                label, r.median, r.best, r.p90, r.usage.cpu_ms, r.usage.peak_mib);
    if (s.bytes > 0) {
        std::printf("  %7.0f MiB/s", static_cast<double>(s.bytes) / static_cast<double>(MiB) /
                                         (r.median / 1000.0));
    }
    std::printf("\n");
}

int Run(int argc, char** argv) {
    std::string baseline, filter;
    double      max_regression = -1;
    bool        list = false, smoke = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--list") { list = true; continue; }
        if (a == "--smoke") { smoke = true; continue; }
        if (i + 1 >= argc) Fail("unknown option or missing value: " + a);
        const char* v = argv[++i];
        if (a == "--baseline") baseline = v;
        else if (a == "--filter") filter = v;
        else if (a == "--max-regression") max_regression = std::atof(v);
        else Fail("unknown option " + a);
    }
    const auto scenarios = AllScenarios();
    if (list) {
        for (const auto& s : scenarios) std::printf("%s\n", s.name.c_str());
        return 0;
    }
    if (max_regression >= 0 && baseline.empty()) Fail("--max-regression needs --baseline");

    std::vector<std::string> exes{fs::read_symlink("/proc/self/exe").string()};
    if (!baseline.empty()) exes.push_back(baseline);

    int ran = 0, failed = 0, regressed = 0;
    for (const auto& s : scenarios) {
        if (s.name.find(filter) == std::string::npos) continue;
        if (s.check_only && !smoke) continue;
        ++ran;
        std::printf("%s\n", s.name.c_str());
        try {
            if (s.check_only) {
                RunScenario(s, {exes[0]}, smoke);
                std::printf("  ok\n");
                continue;
            }
            const auto r = RunScenario(s, exes, smoke);
            if (r.size() == 2) PrintResult("baseline", s, r[1]);
            PrintResult("helper", s, r[0]);
            if (r.size() == 2) {
                const double median = (r[0].median / r[1].median - 1.0) * 100.0;
                const double best   = (r[0].best / r[1].best - 1.0) * 100.0;
                const bool   bad    = max_regression >= 0 && median > max_regression &&
                                 best > max_regression &&
                                 r[0].median - r[1].median > kNoiseFloorMs;
                std::printf("  median %+.1f%%  best %+.1f%%%s\n", median, best,
                            bad ? "  REGRESSION" : "");
                if (bad) ++regressed;
            }
        } catch (const std::exception& e) {
            std::printf("  FAILED: %s\n", e.what());
            ++failed;
        }
        std::fflush(stdout);
    }
    if (ran == 0) Fail("no scenario matches --filter");
    std::printf("\n%d scenarios, %d failed, %d regressed\n", ran, failed, regressed);
    return (failed > 0 || regressed > 0) ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);  // image-format plugins are found through it
    ::signal(SIGPIPE, SIG_IGN);        // a dead helper shows up as a failed write
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--serve") return Serve(argv[2]);
        return Run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "helper_bench: %s\n", e.what());
        return 2;
    }
}
