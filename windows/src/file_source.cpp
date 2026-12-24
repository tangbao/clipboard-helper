#include "file_source.h"

#include <algorithm>
#include <cstdio>
#include <functional>

#include "helper_proto.h"
#include "log.h"

namespace leviathan::clipboard_helper {

namespace {

// A transfer without a record is checked against the version that was reported,
// so dropping one is safe.
constexpr std::size_t kMaxTransfers = 1024;
// A copy can be thousands of paths, an id is small. An id that lost its copy is
// refused; only one that is forgotten altogether would mean the latest copy.
constexpr std::size_t kMaxCopies    = 8;
constexpr std::size_t kMaxBindings  = 1024;
// Reads in any order need few ranges; a reader that needs more counts as
// running until it is idle.
constexpr std::size_t kMaxRanges    = 64;
// Peers ask for 1 MiB at most.
constexpr std::size_t kRetainedBuffer = 1024 * 1024;

std::uint64_t Join(DWORD high, DWORD low) {
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

bool Identify(HANDLE file, FileIdentity& out) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file, &info)) return false;
    out.size       = Join(info.nFileSizeHigh, info.nFileSizeLow);
    out.last_write = Join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
    out.has_index  = true;
    out.volume     = info.dwVolumeSerialNumber;
    out.index      = Join(info.nFileIndexHigh, info.nFileIndexLow);
    return true;
}

// Changes behind an open handle set the last-write time. A shorter file also
// shows as a short read.
bool LastWrite(HANDLE file, std::uint64_t& out) {
    FILE_BASIC_INFO info{};
    if (!::GetFileInformationByHandleEx(file, FileBasicInfo, &info, sizeof(info))) return false;
    out = static_cast<std::uint64_t>(info.LastWriteTime.QuadPart);
    return true;
}

// What differs, or nullptr.
const char* Difference(const FileIdentity& was, const FileIdentity& is) {
    if (was.size != is.size) return "size differs";
    if (was.last_write != is.last_write) return "modified";
    if (was.has_index && is.has_index && (was.volume != is.volume || was.index != is.index)) {
        return "replaced by another file";
    }
    return nullptr;
}

std::size_t HashOf(const std::vector<std::wstring>& files) {
    std::wstring joined;
    for (const auto& file : files) (joined += file) += L'\0';
    return std::hash<std::wstring>{}(joined);
}

std::string Changed(const char* reason) {
    return std::string(proto::kSourceChangedToken) + ": " + reason;
}

struct FileHandle {
    HANDLE h;
    ~FileHandle() { if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h); }
};

}  // namespace

FileIdentity StatFile(const std::wstring& path) {
    FileIdentity id;
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        id.size       = Join(info.nFileSizeHigh, info.nFileSizeLow);
        id.last_write = Join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
    }
    return id;
}

void FileSources::Transfer::Served(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end || served.size() >= kMaxRanges) return;
    auto it = served.upper_bound(begin);
    if (it != served.begin() && std::prev(it)->second >= begin) --it;
    while (it != served.end() && it->first <= end) {
        begin = std::min(begin, it->first);
        end   = std::max(end, it->second);
        it    = served.erase(it);
    }
    served.emplace(begin, end);
}

bool FileSources::Transfer::Complete() const {
    if (version.size == 0) return true;
    return served.size() == 1 && served.begin()->first == 0 && served.begin()->second >= version.size;
}

bool FileSources::Transfer::Finished() const {
    // The end of the file alone would not do: with several requests on their
    // way it can be served before the middle.
    return notified || (readers == 1 && Complete());
}

void FileSources::Report(const std::vector<std::wstring>& paths,
                         const std::vector<FileIdentity>& versions) {
    auto copy = std::make_shared<Copy>();
    copy->sources.reserve(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        copy->sources.push_back({paths[i], versions[i]});
    }
    copy->files = HashOf(paths);
    Publish(std::move(copy));
}

void FileSources::Clear(const std::vector<std::wstring>& files) {
    auto copy = std::make_shared<Copy>();
    copy->local = false;
    copy->files = HashOf(files);
    Publish(std::move(copy));
}

void FileSources::Publish(std::shared_ptr<Copy> copy) {
    std::lock_guard<std::mutex> lock(mu_);
    current_ = std::move(copy);
}

std::shared_ptr<const FileSources::Copy> FileSources::Current() {
    std::lock_guard<std::mutex> lock(mu_);
    return current_;
}

const FileSources::Source* FileSources::At(const Copy* copy, const std::string& file_id) {
    if (copy == nullptr || file_id.empty() || file_id.size() > 9) return nullptr;
    std::size_t index = 0;
    for (const char c : file_id) {
        if (c < '0' || c > '9') return nullptr;
        index = index * 10 + static_cast<std::size_t>(c - '0');
    }
    return index < copy->sources.size() ? &copy->sources[index] : nullptr;
}

const FileSources::Binding* FileSources::Bind(const std::string&                 transfer_id,
                                              const std::shared_ptr<const Copy>& current) {
    const auto it = std::find_if(bindings_.begin(), bindings_.end(),
                                 [&](const Binding& b) { return b.transfer_id == transfer_id; });
    if (it == bindings_.end()) {
        if (current == nullptr) return nullptr;
        bindings_.push_front({transfer_id, current->local, current->files, current});
        if (bindings_.size() > kMaxBindings) bindings_.pop_back();
    } else {
        bindings_.splice(bindings_.begin(), bindings_, it);
        Binding& binding = bindings_.front();
        // Copied again, or reported again: Explorer re-publishes its
        // clipboard when it closes.
        if (binding.local == current->local && binding.files == current->files) binding.copy = current;
    }
    if (bindings_.size() > kMaxCopies) std::next(bindings_.begin(), kMaxCopies)->copy.reset();
    return &bindings_.front();
}

FileSources::Transfer* FileSources::Find(const std::string& transfer_id, const std::string& file_id) {
    const auto it = by_key_.find(Key(transfer_id, file_id));
    if (it == by_key_.end()) return nullptr;
    transfers_.splice(transfers_.begin(), transfers_, it->second);
    return &transfers_.front();
}

FileSources::Transfer& FileSources::Remember(const std::string& transfer_id, const std::string& file_id,
                                             const Source& source) {
    if (transfers_.size() >= kMaxTransfers) {
        // Finished ones first, then the one unused for longest: idle ones
        // go before running ones.
        auto victim = std::find_if(transfers_.rbegin(), transfers_.rend(),
                                   [](const Transfer& t) { return t.Finished(); });
        if (victim == transfers_.rend()) victim = transfers_.rbegin();
        Forget(*victim);
    }
    transfers_.emplace_front();
    Transfer& transfer = transfers_.front();
    transfer.transfer_id = transfer_id;
    transfer.file_id     = file_id;
    transfer.path        = source.path;
    transfer.version     = source.version;
    transfer.last_asked  = clock_();
    transfer.Restart();
    by_key_.emplace(Key(transfer_id, file_id), transfers_.begin());
    return transfer;
}

void FileSources::Forget(const Transfer& transfer) {
    const auto it = by_key_.find(Key(transfer.transfer_id, transfer.file_id));
    transfers_.erase(it->second);
    by_key_.erase(it);
}

bool FileSources::Over(const Transfer& transfer, std::uint64_t now) const {
    // Nothing served: the first read failed, or the file changed during it.
    return transfer.served.empty() || transfer.Finished() ||
           now - transfer.last_asked >= idle_ms_;
}

bool FileSources::Read(const std::string& transfer_id, const std::string& file_id,
                       std::uint64_t offset, std::uint32_t want, Chunk& out) {
    out = Chunk{};
    const auto     current  = Current();
    const Binding* binding  = Bind(transfer_id, current);
    if (binding == nullptr) return false;
    if (!binding->local) {
        if (binding->copy == current) return false;
        out.error = "no longer on the clipboard";
        return true;
    }
    Transfer*     transfer = Find(transfer_id, file_id);
    const Source* source   = At(binding->copy.get(), file_id);
    if (source == nullptr && transfer == nullptr) {
        if (binding->copy != nullptr) return false;
        out.error = "this copy is no longer known";
        return true;
    }
    out.error = ReadSource(transfer_id, file_id, offset, want, transfer, source, out);
    if (!out.error.empty()) {
        out.data    = nullptr;
        out.size    = 0;
        out.is_last = true;
    }
    return true;
}

std::string FileSources::ReadSource(const std::string& transfer_id, const std::string& file_id,
                                    std::uint64_t offset, std::uint32_t want,
                                    Transfer* transfer, const Source* current, Chunk& out) {
    const std::uint64_t now = clock_();
    const bool start = offset == 0;
    const bool over  = transfer != nullptr && Over(*transfer, now);
    if (!start && transfer != nullptr) {
        // Everything was served, so this is another reader. The last chunk
        // alone may be one whose reply was lost.
        if (transfer->readers == 1 && transfer->Complete() && offset < transfer->version.size &&
            transfer->version.size - offset > want) {
            ++transfer->readers;
        }
        transfer->last_asked = now;
    }
    // A reader stops for good when it is told. That a new paste was refused
    // tells the running one nothing yet.
    const auto refuse = [&](const char* reason) {
        if (transfer != nullptr) {
            transfer->changed = true;
            if (!start) transfer->notified = true;
        }
        return Changed(reason);
    };
    if (!start && transfer != nullptr && transfer->changed) return refuse("changed");
    const std::wstring& path = transfer != nullptr && (!start || current == nullptr)
                                   ? transfer->path : current->path;

    // Open shared-read so concurrent paste/preview operations on the same
    // file don't lock us out. CreateFileW + ReadFile is simpler than
    // std::ifstream for Win32 paths (handles >MAX_PATH after manifesto and
    // wide chars natively).
    //
    // Opened anew for every chunk: a handle kept open would block deleting or
    // renaming the folder, and hide that the path names another file now.
    const FileHandle file{::CreateFileW(path.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING,
                                        FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "FILE_CHUNK_REQUEST: CreateFileW failed: lastError=%lu", err);
        LH_LOG_WARN(buf);
        // Gone after the transfer began is a change; anything else (a sharing
        // violation, a network drive) may pass.
        if (!start && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            return refuse("deleted or moved");
        }
        return "open failed";
    }

    FileIdentity before;
    if (!Identify(file.h, before)) return "stat failed";
    if (start) {
        const bool same = transfer != nullptr && !transfer->changed && transfer->path == path &&
                          Difference(transfer->version, before) == nullptr;
        if (transfer != nullptr && !same && !over) {
            // Another paste may still be reading the version that is gone,
            // and would get chunks of this one, also if the file was copied
            // again. It ends too, with its next chunk.
            return refuse("changed during another transfer of it");
        }
        // The receiver stops at the reported size, so a file edited between
        // copy and paste is fine only if that still holds.
        if (before.size != (current != nullptr ? current->version : transfer->version).size) {
            return Changed("not the announced size");
        }
        if (transfer == nullptr) {
            transfer = &Remember(transfer_id, file_id, {path, before});
        } else if (over || !same) {
            transfer->path    = path;
            transfer->version = before;
            transfer->Restart();
        } else if (transfer->Begun()) {   // not if later chunks came first
            ++transfer->readers;
        }
        transfer->last_asked = now;
    } else {
        // Without a record the version that was reported is the one to match.
        if (transfer == nullptr) transfer = &Remember(transfer_id, file_id, *current);
        if (const char* difference = Difference(transfer->version, before)) return refuse(difference);
        transfer->version = before;  // adds the file index
    }

    const std::uint64_t left = before.size > offset ? before.size - offset : 0;
    const DWORD         take = static_cast<DWORD>(std::min<std::uint64_t>(want, left));
    if (buffer_.size() > kRetainedBuffer && take <= kRetainedBuffer) {
        std::vector<std::uint8_t>().swap(buffer_);
    }
    if (buffer_.size() < take) buffer_.resize(take);
    DWORD got = 0;
    if (take > 0) {
        OVERLAPPED at{};
        at.Offset     = static_cast<DWORD>(offset);
        at.OffsetHigh = static_cast<DWORD>(offset >> 32);
        if (!::ReadFile(file.h, buffer_.data(), take, &got, &at) &&
            ::GetLastError() != ERROR_HANDLE_EOF) {
            return "read failed";
        }
    }
    std::uint64_t last_write = 0;
    if (!LastWrite(file.h, last_write)) return "stat failed";
    if (got != take) return refuse("size differs");
    if (last_write != before.last_write) return refuse("modified");

    transfer->Served(offset, offset + got);
    out.data = buffer_.data();
    out.size = got;
    // is_last when fewer bytes than requested are left (i.e. we hit EOF).
    // This is exactly the macOS helper's convention so the Go
    // FileChunkReader call boundary stays identical.
    out.is_last = got < want;
    return {};
}

}  // namespace leviathan::clipboard_helper
