#pragma once
//
// file_source — serves byte ranges of locally copied files and notices when a
// file is changed while a peer is still reading it.
//
// A paste is many separate requests. Without this check a file edited half-way
// arrives as a mix of two versions with nothing to show for it.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace leviathan::clipboard_helper {

// What tells one version of a file from another.
struct FileIdentity {
    std::uint64_t size{0};
    std::uint64_t last_write{0};   // FILETIME ticks
    // Known only once the file has been opened.
    bool          has_index{false};
    std::uint32_t volume{0};
    std::uint64_t index{0};
};

// Size and last-write time without opening the file, so reporting a copy of
// thousands of files stays cheap. All zero when the file cannot be queried.
FileIdentity StatFile(const std::wstring& path);

// The files of the latest copy, and what running transfers read from.
//
// A transfer is one (transfer_id, file_id). It keeps reading the file it began
// with, also after something else was copied, and every chunk must come from
// the version it began with.
//
// Two pastes of one copy may look like the same transfer. A transfer_id never
// means a later copy, unless that has the same full paths: copied again after
// an edit, or published again by Explorer. The file may be a new version then,
// and only the end of the running transfer makes room for it.
class FileSources {
public:
    using ClockFn = std::function<std::uint64_t()>;   // milliseconds

    explicit FileSources(std::uint64_t idle_ms = 60'000, ClockFn clock = &::GetTickCount64)
        : idle_ms_(idle_ms), clock_(std::move(clock)) {}

    // A copy was reported to the peer; file_id is the decimal index.
    // `versions` are the StatFile results that were reported.
    void Report(const std::vector<std::wstring>& paths, const std::vector<FileIdentity>& versions);
    // Files without a path were reported instead. Their transfers are not
    // served here, and are remembered so that no local file answers for them.
    // `files` is what is known to tell them from others, such as the name.
    void Clear(const std::vector<std::wstring>& files = {});

    struct Chunk {
        const std::uint8_t* data{nullptr};  // valid until the next Read
        std::size_t         size{0};
        bool                is_last{true};
        // For the peer, empty on success. A change is reported as
        // proto::kSourceChangedToken plus a reason.
        std::string         error;
    };

    // Reads up to `want` bytes at `offset`. False when the file is unknown.
    // To be called from one thread; Report and Clear may run on another.
    bool Read(const std::string& transfer_id, const std::string& file_id,
              std::uint64_t offset, std::uint32_t want, Chunk& out);

private:
    struct Source {
        std::wstring  path;
        FileIdentity  version;
    };
    using Sources = std::vector<Source>;
    struct Copy {
        bool          local{true};
        std::size_t   files{0};          // hash of the full paths, or of what Clear got
        Sources       sources;           // empty unless local
    };
    // Which copy a transfer_id means.
    struct Binding {
        std::string                 transfer_id;
        bool                        local{true};
        std::size_t                 files{0};
        std::shared_ptr<const Copy> copy;   // dropped before the rest
    };

    struct Transfer {
        std::string   transfer_id;
        std::string   file_id;
        std::wstring  path;
        FileIdentity  version;
        bool          changed{false};    // refuse the rest
        bool          notified{false};   // and the reader was told, which ends it
        std::uint64_t last_asked{0};
        // To tell when nobody reads this version any more: how many pastes
        // may be reading, and the byte ranges served since the first began.
        int                                    readers{0};   // 1 or more
        std::map<std::uint64_t, std::uint64_t> served;   // begin → end

        void Restart() { changed = notified = false; readers = 1; served.clear(); }
        void Served(std::uint64_t begin, std::uint64_t end);
        bool Complete() const;
        bool Begun() const { return !served.empty() && served.begin()->first == 0; }
        bool Finished() const;
    };

    std::string ReadSource(const std::string& transfer_id, const std::string& file_id,
                           std::uint64_t offset, std::uint32_t want,
                           Transfer* transfer, const Source* current, Chunk& out);
    // Whether a new version may replace the one of `transfer`.
    bool Over(const Transfer& transfer, std::uint64_t now) const;
    Transfer* Find(const std::string& transfer_id, const std::string& file_id);
    Transfer& Remember(const std::string& transfer_id, const std::string& file_id,
                       const Source& source);
    static std::string Key(const std::string& transfer_id, const std::string& file_id) {
        return transfer_id + '\n' + file_id;
    }
    void Forget(const Transfer& transfer);
    void Publish(std::shared_ptr<Copy> copy);
    std::shared_ptr<const Copy> Current();
    // The copy that was current when transfer_id was first asked for, or the
    // latest one of the same files. Null when nothing was copied yet.
    const Binding* Bind(const std::string& transfer_id, const std::shared_ptr<const Copy>& current);
    static const Source* At(const Copy* copy, const std::string& file_id);

    const std::uint64_t idle_ms_;
    const ClockFn       clock_;

    std::mutex                     mu_;        // the two below
    std::shared_ptr<const Copy>    current_;

    // Used by Read only.
    std::list<Transfer> transfers_;            // most recent first
    std::unordered_map<std::string, std::list<Transfer>::iterator> by_key_;
    std::list<Binding>  bindings_;             // most recent first
    // Kept between chunks: a new buffer is zeroed and page-faulted each time.
    std::vector<std::uint8_t> buffer_;
};

}  // namespace leviathan::clipboard_helper
