// socket_server tests — exercise the AF_UNIX listener and length-
// prefixed framing end-to-end with a real Unix socket pair. Each test
// uses a per-test socket path under $TMPDIR / /tmp so parallel test
// runs don't collide.

#include "socket_server.h"
#include "test_lite.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using leviathan::clipboard_helper::SocketServer;

namespace {

std::string MakeSocketPath(const char* tag) {
    // /tmp is reliably world-writable on every distro and uses tmpfs in
    // CI, so unlink-and-recreate is fast. We embed the test PID and a
    // tag so parallel ctest runs don't collide.
    char buf[256];
    std::snprintf(buf, sizeof(buf), "/tmp/clipboard-helper-test-%d-%s.sock",
                  static_cast<int>(::getpid()), tag);
    return std::string(buf);
}

// Connect a client socket to `path` and return the fd. Returns -1 on
// failure with errno preserved.
int ClientConnect(const std::string& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

// Retry connect a few times — Start() returns once the listener fd is
// installed, but accept() races with the worker thread spinning up.
int ClientConnectWithRetry(const std::string& path,
                           std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const int fd = ClientConnect(path);
        if (fd >= 0) return fd;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return -1;
}

bool WriteAll(int fd, const std::uint8_t* data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) { sent += static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool ReadAll(int fd, std::uint8_t* data, std::size_t len) {
    std::size_t got = 0;
    while (got < len) {
        const ssize_t n = ::read(fd, data + got, len - got);
        if (n > 0) { got += static_cast<std::size_t>(n); continue; }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        return false;
    }
    return true;
}

void WriteLengthLE(std::uint8_t out[4], std::uint32_t len) {
    out[0] = static_cast<std::uint8_t>(len & 0xFF);
    out[1] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
    out[2] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
    out[3] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
}

std::uint32_t ReadLengthLE(const std::uint8_t in[4]) {
    return static_cast<std::uint32_t>(in[0])
         | (static_cast<std::uint32_t>(in[1]) << 8)
         | (static_cast<std::uint32_t>(in[2]) << 16)
         | (static_cast<std::uint32_t>(in[3]) << 24);
}

// Synchronously read one full frame from `fd`. Returns true on success.
bool ReadOneFrame(int fd, std::vector<std::uint8_t>& out) {
    std::uint8_t header[4];
    if (!ReadAll(fd, header, sizeof(header))) return false;
    const std::uint32_t len = ReadLengthLE(header);
    out.resize(len);
    if (len == 0) return true;
    return ReadAll(fd, out.data(), len);
}

}  // namespace

// ─── Start / Stop lifecycle ───────────────────────────────────────────────

TEST(SocketServer, StartCreatesSocketFile) {
    const auto path = MakeSocketPath("start-creates");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{}; }));
    // Listener fd is up; client can connect.
    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    EXPECT_GE(cfd, 0);
    if (cfd >= 0) ::close(cfd);
    s.Stop();
}

TEST(SocketServer, StopUnlinksSocketFile) {
    const auto path = MakeSocketPath("stop-unlinks");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{}; }));
    s.Stop();
    EXPECT_NE(::access(path.c_str(), F_OK), 0);
}

TEST(SocketServer, StopIsIdempotent) {
    const auto path = MakeSocketPath("stop-idempotent");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{}; }));
    s.Stop();
    s.Stop();  // must not hang / crash
    EXPECT_TRUE(s.IsStopped());
}

// ─── OnConnect ────────────────────────────────────────────────────────────

TEST(SocketServer, OnConnectGreetingDeliveredAsFirstFrame) {
    const auto path = MakeSocketPath("on-connect");
    SocketServer s;
    const std::vector<std::uint8_t> greet = {0xAA, 0xBB, 0xCC};
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        [greet]() { return greet; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    std::vector<std::uint8_t> frame;
    ASSERT_TRUE(ReadOneFrame(cfd, frame));
    ASSERT_EQ(frame.size(), greet.size());
    for (std::size_t i = 0; i < greet.size(); ++i) {
        EXPECT_EQ(static_cast<int>(frame[i]), static_cast<int>(greet[i]));
    }
    ::close(cfd);
    s.Stop();
}

// ─── Request/Reply framing ────────────────────────────────────────────────

TEST(SocketServer, HandlerEchoesFrame) {
    const auto path = MakeSocketPath("handler-echo");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>& in) { return in; },
                        []() { return std::vector<std::uint8_t>{}; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    std::uint8_t       header[4];
    WriteLengthLE(header, sizeof(payload));
    ASSERT_TRUE(WriteAll(cfd, header, sizeof(header)));
    ASSERT_TRUE(WriteAll(cfd, payload, sizeof(payload)));

    std::vector<std::uint8_t> reply;
    ASSERT_TRUE(ReadOneFrame(cfd, reply));
    ASSERT_EQ(reply.size(), sizeof(payload));
    for (std::size_t i = 0; i < sizeof(payload); ++i) {
        EXPECT_EQ(static_cast<int>(reply[i]), static_cast<int>(payload[i]));
    }
    ::close(cfd);
    s.Stop();
}

TEST(SocketServer, HandlerEmptyReplyMeansNoReply) {
    const auto path = MakeSocketPath("handler-noreply");
    SocketServer s;
    std::atomic<int> handler_calls{0};
    ASSERT_TRUE(s.Start(path,
                        [&handler_calls](const std::vector<std::uint8_t>&) {
                            handler_calls.fetch_add(1);
                            return std::vector<std::uint8_t>{};
                        },
                        []() { return std::vector<std::uint8_t>{}; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    const std::uint8_t header[4] = {0, 0, 0, 0};  // zero-length frame
    ASSERT_TRUE(WriteAll(cfd, header, sizeof(header)));

    // Give the worker a moment to see the frame and decide there's no
    // reply. (No bytes back so we can't synchronise on a reply.)
    for (int i = 0; i < 100 && handler_calls.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(handler_calls.load(), 1);

    // The connection should still be open — closing from the client
    // side now exercises the worker's read-EOF path.
    ::close(cfd);
    s.Stop();
}

// ─── Asynchronous SendFrame ───────────────────────────────────────────────

TEST(SocketServer, SendFrameFromExternalThread) {
    const auto path = MakeSocketPath("send-frame");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{}; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    // SendFrame is allowed once the worker has set client_fd_. There's
    // a tiny race window between accept returning and the worker
    // assigning client_fd_; retry a few times.
    const std::vector<std::uint8_t> payload = {0xDE, 0xAD, 0xBE, 0xEF};
    bool sent = false;
    for (int i = 0; i < 100 && !sent; ++i) {
        sent = s.SendFrame(payload);
        if (!sent) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(sent);

    std::vector<std::uint8_t> got;
    ASSERT_TRUE(ReadOneFrame(cfd, got));
    ASSERT_EQ(got.size(), payload.size());
    for (std::size_t i = 0; i < payload.size(); ++i) {
        EXPECT_EQ(static_cast<int>(got[i]), static_cast<int>(payload[i]));
    }
    ::close(cfd);
    s.Stop();
}

// ─── Oversized frame rejection ────────────────────────────────────────────

TEST(SocketServer, OversizedInboundFrameClosesConnection) {
    const auto path = MakeSocketPath("oversized");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{}; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    // Advertise a frame just over the cap. The worker must abort the
    // session without reading the body (which we never send anyway).
    std::uint8_t header[4];
    WriteLengthLE(header, SocketServer::kMaxFrameSize + 1);
    ASSERT_TRUE(WriteAll(cfd, header, sizeof(header)));

    // Subsequent reads from the client should observe EOF as the
    // worker closes the socket. Wait up to 2s.
    char     dummy[16];
    ssize_t  n  = 0;
    bool     eof = false;
    for (int i = 0; i < 200; ++i) {
        n = ::read(cfd, dummy, sizeof(dummy));
        if (n == 0) { eof = true; break; }
        if (n < 0 && errno != EINTR && errno != EAGAIN) { eof = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(eof);
    ::close(cfd);
    s.Stop();
}

// ─── Split-frame reassembly ───────────────────────────────────────────────

TEST(SocketServer, SplitFrameReassembledByReadExact) {
    const auto path = MakeSocketPath("split-frame");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>& in) { return in; },
                        []() { return std::vector<std::uint8_t>{}; }));

    const int cfd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    ASSERT_TRUE(cfd >= 0);

    // Send the length prefix one byte at a time, then the body in two
    // halves, with small sleeps between each chunk. ReadExact must
    // reassemble correctly.
    const std::uint8_t payload[] = {'h','e','l','l','o','w','o','r','l','d'};
    std::uint8_t       header[4];
    WriteLengthLE(header, sizeof(payload));

    for (std::size_t i = 0; i < sizeof(header); ++i) {
        ASSERT_TRUE(WriteAll(cfd, header + i, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(WriteAll(cfd, payload, 4));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(WriteAll(cfd, payload + 4, sizeof(payload) - 4));

    std::vector<std::uint8_t> reply;
    ASSERT_TRUE(ReadOneFrame(cfd, reply));
    ASSERT_EQ(reply.size(), sizeof(payload));
    for (std::size_t i = 0; i < sizeof(payload); ++i) {
        EXPECT_EQ(static_cast<int>(reply[i]), static_cast<int>(payload[i]));
    }
    ::close(cfd);
    s.Stop();
}

// ─── Large frames: partial writes, closed peers, buffer lifetime ─────────

namespace {

std::vector<std::uint8_t> Pattern(std::size_t n) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>((i * 31 + i / 251) & 0xFF);
    return v;
}

// Server side of the connection on `path`. Only valid inside on_connect,
// which runs right after accept(). The listener shares the name, hence the
// SO_ACCEPTCONN check.
int AcceptedFd(const std::string& path) {
    for (int fd = 3; fd < 1024; ++fd) {
        sockaddr_un addr{};
        socklen_t   len       = sizeof(addr);
        int         listening = 1;
        socklen_t   opt_len   = sizeof(listening);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0 &&
            addr.sun_family == AF_UNIX && path == addr.sun_path &&
            ::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &opt_len) == 0 &&
            listening == 0) {
            return fd;
        }
    }
    return -1;
}

// Connected client that gives up instead of hanging when bytes are missing.
int ClientWithTimeout(const std::string& path) {
    const int     fd = ClientConnectWithRetry(path, std::chrono::seconds(2));
    const timeval timeout{5, 0};
    if (fd >= 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

std::atomic<int> g_signals{0};

}  // namespace

// With the smallest send buffer the sender is asleep inside sendmsg nearly all
// the time, and a signal makes it return with only part of the frame written.
TEST(SocketServer, InterruptedPartialWritesDeliverTheWholeFrame) {
    const auto        path = MakeSocketPath("partial-write");
    std::atomic<bool> small_buffer{false};
    SocketServer      s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        [&]() {
                            const int size = 1;  // the kernel rounds up to its minimum
                            small_buffer = ::setsockopt(AcceptedFd(path), SOL_SOCKET, SO_SNDBUF,
                                                        &size, sizeof(size)) == 0;
                            return std::vector<std::uint8_t>{0x01};
                        }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    std::vector<std::uint8_t> greeting;
    ASSERT_TRUE(ReadOneFrame(cfd, greeting));
    EXPECT_TRUE(small_buffer.load());

    struct sigaction sa {}, old {};
    sa.sa_handler = [](int) { g_signals.fetch_add(1); };
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(::sigaction(SIGUSR1, &sa, &old), 0);
    g_signals = 0;

    const auto        payload = Pattern(2 * 1024 * 1024 + 7);
    std::atomic<bool> sent{false};
    std::thread       sender([&] { sent = s.SendFrame(payload); });

    std::uint8_t header[4];
    bool         ok = ReadAll(cfd, header, sizeof(header));
    EXPECT_TRUE(ok);
    EXPECT_EQ(static_cast<std::size_t>(ReadLengthLE(header)), payload.size());
    std::vector<std::uint8_t> got(payload.size());
    for (std::size_t pos = 0; ok && pos < got.size();) {
        const std::size_t n = std::min<std::size_t>(32 * 1024, got.size() - pos);
        // Let the sender fill the buffer and fall asleep, then interrupt it.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ::pthread_kill(sender.native_handle(), SIGUSR1);
        ok = ReadAll(cfd, got.data() + pos, n);
        pos += n;
    }
    if (!ok) ::shutdown(cfd, SHUT_RDWR);  // frees a sender that is still blocked
    sender.join();
    ::sigaction(SIGUSR1, &old, nullptr);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(sent.load());
    EXPECT_GT(g_signals.load(), 0);
    EXPECT_TRUE(got == payload);

    // The stream is still in step for the next frame.
    const std::vector<std::uint8_t> next{9, 8, 7};
    std::vector<std::uint8_t>       got_next;
    EXPECT_TRUE(s.SendFrame(next));
    EXPECT_TRUE(ReadOneFrame(cfd, got_next));
    EXPECT_EQ(got_next, next);
    ::close(cfd);
    s.Stop();
}

// SIGPIPE keeps its default action here: a send without MSG_NOSIGNAL would
// kill the test process.
TEST(SocketServer, PeerClosingMidFrameFailsTheSend) {
    const auto        path = MakeSocketPath("peer-closes");
    std::atomic<int>  disconnected{0};
    SocketServer      s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{0x01}; },
                        [&] { ++disconnected; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    std::vector<std::uint8_t> greeting;
    ASSERT_TRUE(ReadOneFrame(cfd, greeting));

    std::atomic<bool> sent{true};
    std::thread       sender([&] { sent = s.SendFrame(Pattern(8 * 1024 * 1024)); });
    std::uint8_t      some[1000];
    EXPECT_TRUE(ReadAll(cfd, some, sizeof(some)));
    ::close(cfd);
    sender.join();
    EXPECT_FALSE(sent.load());

    for (int i = 0; i < 200 && disconnected.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    s.Stop();
    EXPECT_EQ(disconnected.load(), 1);
}

TEST(SocketServer, PeerClosingMidReplyEndsTheSession) {
    const auto        path = MakeSocketPath("peer-closes-reply");
    std::atomic<int>  disconnected{0};
    SocketServer      s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return Pattern(8 * 1024 * 1024); },
                        []() { return std::vector<std::uint8_t>{}; },
                        [&] { ++disconnected; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    const std::uint8_t request[] = {1, 0, 0, 0, 0x55};
    ASSERT_TRUE(WriteAll(cfd, request, sizeof(request)));
    std::uint8_t some[1000];
    EXPECT_TRUE(ReadAll(cfd, some, sizeof(some)));
    ::close(cfd);
    for (int i = 0; i < 200 && disconnected.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    s.Stop();
    EXPECT_EQ(disconnected.load(), 1);
}

TEST(SocketServer, SendFrameSizeLimits) {
    const auto   path = MakeSocketPath("size-limits");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{0x01}; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    std::vector<std::uint8_t> frame;
    ASSERT_TRUE(ReadOneFrame(cfd, frame));

    // Over the cap: refused without a single byte on the wire, so the empty
    // frame after it is the next thing the client sees.
    EXPECT_FALSE(s.SendFrame(std::vector<std::uint8_t>(SocketServer::kMaxFrameSize + 1)));
    EXPECT_TRUE(s.SendFrame({}));
    ASSERT_TRUE(ReadOneFrame(cfd, frame));
    EXPECT_TRUE(frame.empty());

    const auto        largest = Pattern(SocketServer::kMaxFrameSize);
    std::atomic<bool> sent{false};
    std::thread       sender([&] { sent = s.SendFrame(largest); });
    const bool        ok = ReadOneFrame(cfd, frame);
    if (!ok) ::shutdown(cfd, SHUT_RDWR);
    sender.join();
    EXPECT_TRUE(ok);
    EXPECT_TRUE(sent.load());
    EXPECT_TRUE(frame == largest);
    ::close(cfd);
    s.Stop();
}

TEST(SocketServer, LargeInboundFrameDoesNotPinItsBuffer) {
    const auto   path = MakeSocketPath("buffer-release");
    SocketServer s;
    // Replies with the capacity of the buffer the frame arrived in.
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>& in) {
                            std::vector<std::uint8_t> out(4);
                            WriteLengthLE(out.data(), static_cast<std::uint32_t>(in.capacity()));
                            return out;
                        },
                        []() { return std::vector<std::uint8_t>{}; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);

    std::uint32_t capacity[2] = {0, 0};
    const std::size_t sizes[2] = {8 * 1024 * 1024, 16};
    for (int i = 0; i < 2; ++i) {
        const auto                payload = Pattern(sizes[i]);
        std::uint8_t              header[4];
        std::vector<std::uint8_t> reply;
        WriteLengthLE(header, static_cast<std::uint32_t>(payload.size()));
        ASSERT_TRUE(WriteAll(cfd, header, sizeof(header)));
        ASSERT_TRUE(WriteAll(cfd, payload.data(), payload.size()));
        ASSERT_TRUE(ReadOneFrame(cfd, reply));
        ASSERT_EQ(reply.size(), static_cast<std::size_t>(4));
        capacity[i] = ReadLengthLE(reply.data());
    }
    EXPECT_GE(static_cast<std::size_t>(capacity[0]), sizes[0]);
    EXPECT_LE(static_cast<std::size_t>(capacity[1]), SocketServer::kKeepBufferSize);
    ::close(cfd);
    s.Stop();
}

TEST(SocketServer, PeerClosingMidRequestNeverReachesTheHandler) {
    const auto       path = MakeSocketPath("peer-closes-request");
    std::atomic<int> disconnected{0}, handled{0};
    SocketServer     s;
    ASSERT_TRUE(s.Start(path,
                        [&](const std::vector<std::uint8_t>&) {
                            ++handled;
                            return std::vector<std::uint8_t>{};
                        },
                        []() { return std::vector<std::uint8_t>{}; },
                        [&] { ++disconnected; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    std::uint8_t header[4];
    WriteLengthLE(header, 1000);
    ASSERT_TRUE(WriteAll(cfd, header, sizeof(header)));
    ASSERT_TRUE(WriteAll(cfd, Pattern(999).data(), 999));
    ::close(cfd);
    for (int i = 0; i < 200 && disconnected.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    s.Stop();
    EXPECT_EQ(disconnected.load(), 1);
    EXPECT_EQ(handled.load(), 0);
}

// The parent is alive but does not read: quitting must not wait for it.
TEST(SocketServer, StopEndsASendTheParentIsNotReading) {
    const auto   path = MakeSocketPath("stop-blocked-send");
    SocketServer s;
    ASSERT_TRUE(s.Start(path,
                        [](const std::vector<std::uint8_t>&) { return std::vector<std::uint8_t>{}; },
                        []() { return std::vector<std::uint8_t>{0x01}; }));
    const int cfd = ClientWithTimeout(path);
    ASSERT_TRUE(cfd >= 0);
    std::vector<std::uint8_t> greeting;
    ASSERT_TRUE(ReadOneFrame(cfd, greeting));

    std::atomic<bool> sent{true}, stopped{false};
    std::thread       sender([&] { sent = s.SendFrame(Pattern(8 * 1024 * 1024)); });
    std::uint8_t      header[4];
    EXPECT_TRUE(ReadAll(cfd, header, sizeof(header)));  // the send is under way
    std::thread stopper([&] {
        s.Stop();
        stopped = true;
    });
    for (int i = 0; i < 300 && !stopped.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(stopped.load());
    ::close(cfd);  // lets a stuck Stop() finish, so a failure is not a hang
    stopper.join();
    sender.join();
    EXPECT_FALSE(sent.load());
}
