#pragma once
//
// dispatch — routes inbound HelperMessage frames to the ClipboardManager
// and pushes outbound events (CLIPBOARD_CHANGED, DATA_REQUEST) back to
// the parent via the SocketServer. For local file copies it also owns
// the file_id → path map that FILE_CHUNK_REQUEST is served from, so the
// FILES wire shape does not depend on which backend is live.
//
// The Dispatcher does NOT own the ClipboardManager or SocketServer —
// main.cpp constructs all three and wires them together. Lifetimes:
// Dispatcher must outlive the ClipboardManager callbacks it installs
// and any in-flight frame handling. main.cpp's Stop() ordering is:
//
//     watchdog.Stop();        // first: no new shutdown triggers
//     socket_server.Stop();   // drain inbound; waits for handler
//     dispatcher.Detach();    // clear ClipboardManager callbacks
//     // destructors run in reverse order

#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "helper_proto.h"

namespace leviathan::clipboard_helper {

class ClipboardManager;
class SocketServer;

class Dispatcher {
public:
    using NowFn = std::function<std::chrono::steady_clock::time_point()>;

    // A transfer nobody asked a chunk of for this long is over.
    static constexpr std::chrono::seconds kTransferIdle{60};

    // `now` and `transfer_idle` are for tests.
    Dispatcher(ClipboardManager* clipboard,
               SocketServer*     socket,
               std::function<void()> on_shutdown_request,
               NowFn                 now           = &std::chrono::steady_clock::now,
               std::chrono::milliseconds transfer_idle = kTransferIdle);
    ~Dispatcher();

    Dispatcher(const Dispatcher&)            = delete;
    Dispatcher& operator=(const Dispatcher&) = delete;

    // Install callbacks on the ClipboardManager so OS-clipboard changes
    // and OS-paste triggers turn into CLIPBOARD_CHANGED / DATA_REQUEST
    // frames pushed via the SocketServer.
    void Attach();

    // Reverse Attach(). Detaches our callbacks from the ClipboardManager
    // and stops responding to inbound frames. Safe to call once; idempotent.
    void Detach();

    // SocketServer::FrameHandler — invoked for every inbound frame.
    // Returns any synchronous reply bytes (e.g. CLIPBOARD_CONTENT for
    // GET_CLIPBOARD); empty vector means no immediate reply (events
    // like CLIPBOARD_CHANGED are pushed asynchronously via Attach()).
    std::vector<std::uint8_t> Handle(const std::vector<std::uint8_t>& frame);

    // SocketServer::OnConnectFn — returns the READY frame to send the
    // moment a client connects.
    std::vector<std::uint8_t> OnConnect();

private:
    std::vector<std::uint8_t> HandleSetClipboard(const std::uint8_t* data, std::size_t len);
    std::vector<std::uint8_t> HandleAnnounceDelayed(const std::uint8_t* data, std::size_t len);
    std::vector<std::uint8_t> HandleProvideData(const std::uint8_t* data, std::size_t len);
    std::vector<std::uint8_t> HandleGetClipboard();
    std::vector<std::uint8_t> HandleShutdown();
    std::vector<std::uint8_t> HandleFileChunkRequest(const std::uint8_t* data, std::size_t len);

    // Backend callbacks (installed by Attach). Run on whichever thread
    // the backend reports from — the Qt main thread for X11, a detached
    // receive worker for the Wayland backends.
    void OnLocalTextChanged(const std::string& utf8);
    void OnLocalFilesChanged(const std::vector<std::string>& abs_paths);
    void OnLocalImageChanged(const std::vector<std::uint8_t>& png);

    // DATA_REQUEST content_type for `content_hash`: the type of the
    // ANNOUNCE_DELAYED that carried that hash, or TEXT when the hash is
    // not the current announcement.
    proto::ClipboardContentType AnnouncedTypeFor(const std::string& content_hash);

    // Which file, in which state, the bytes of a transfer come from.
    struct FileVersion {
        dev_t        dev{};
        ino_t        ino{};
        std::int64_t size{0};
        timespec     mtime{};

        explicit FileVersion(const struct stat& st)
            : dev(st.st_dev), ino(st.st_ino), size(st.st_size), mtime(st.st_mtim) {}
        // Not ctime: chmod, a new hard link or an extended attribute moves it
        // too, and must not cancel a transfer.
        bool operator==(const FileVersion& o) const {
            return dev == o.dev && ino == o.ino && size == o.size &&
                   mtime.tv_sec == o.mtime.tv_sec && mtime.tv_nsec == o.mtime.tv_nsec;
        }
        bool operator!=(const FileVersion& o) const { return !(*this == o); }
    };

    // One file of the most recently reported local FILES change. The
    // path comes only from our own clipboard observation — never from a
    // FILE_CHUNK_REQUEST — so the parent can read exactly the files the
    // user copied and nothing else.
    struct LocalFile {
        std::string   abs_path;
        bool          is_directory{false};
        std::uint64_t size{0};  // as announced to the parent
        FileVersion   version;  // when it was reported
    };

    // One file being sent. The parent derives transfer ids from the clipboard
    // contents, so pasting the same copy twice gives two transfers that share
    // one record; the second must not move the first to another version.
    struct Transfer {
        std::string key;              // from transfer_id and file_id
        std::string path;
        FileVersion version;          // the bytes sent so far come from this one
        bool        changed{false};   // the source changed under it: cancelled
        bool        notified{false};  // ... and a request above offset 0 was told so
        std::chrono::steady_clock::time_point last_request;

        // To tell when nobody reads this version any more: how many pastes
        // may be reading, and the ranges served since the first one began.
        int                                    readers{1};
        std::map<std::uint64_t, std::uint64_t> served;  // begin → end

        void Served(std::uint64_t begin, std::uint64_t end);
        bool Complete() const;
        bool Ended() const { return notified || (readers == 1 && Complete()); }
    };

    // All of these need files_mu_.
    Transfer* FindTransfer(const std::string& key);
    bool      IsOver(const Transfer& t) const;
    void      RemoveTransfer(std::list<Transfer>::iterator it);
    Transfer& AddTransfer(const std::string& key, const std::string& path,
                          const FileVersion& version);

    ClipboardManager*     clipboard_;
    SocketServer*         socket_;
    std::function<void()> on_shutdown_request_;
    NowFn                 now_;
    const std::chrono::milliseconds transfer_idle_;
    std::atomic<bool>     attached_{false};

    // Serialises "replace the file map + push CLIPBOARD_CHANGED" across
    // backend threads so the map always describes the LAST frame the
    // parent received (two Wayland receive workers can finish in either
    // order). Never taken on the socket thread: Handle() must not wait
    // behind a SendFrame that is itself waiting for the parent to read.
    std::mutex            report_mu_;

    // Guards local_files_ and transfers_. Taken briefly by the report path
    // (swap) and by HandleFileChunkRequest on the socket thread (lookup);
    // never held across I/O.
    std::mutex            files_mu_;
    std::unordered_map<std::string, LocalFile> local_files_;  // file_id → file

    // Most recently served first. Deliberately not reset by a new report: a
    // transfer still running must not go on with another file, or with an
    // edited one the user copied again.
    static constexpr std::size_t kMaxTransfers = 1024;
    std::list<Transfer>          transfers_;
    std::unordered_map<std::string, std::list<Transfer>::iterator> transfer_index_;  // by key

    // Last ANNOUNCE_DELAYED, written on the socket thread and read from
    // the backend thread that raises DATA_REQUEST.
    std::mutex                  announce_mu_;
    std::string                 announced_hash_;
    proto::ClipboardContentType announced_type_{proto::ClipboardContentType::Text};
};

}  // namespace leviathan::clipboard_helper
