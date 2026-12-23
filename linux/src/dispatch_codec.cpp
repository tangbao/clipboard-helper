#include "dispatch_codec.h"

#include <chrono>

#include "proto_wire.h"

namespace leviathan::clipboard_helper::dispatch_codec {

using proto::ClipboardContentType;
using proto::HelperMessageType;
using proto_wire::Reader;
using proto_wire::WireType;
using proto_wire::Writer;

std::uint64_t NowUnixMillis() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

// ─── Encoders ────────────────────────────────────────────────────────────

std::vector<std::uint8_t> EncodeReady(ClockFn clock) {
    Writer w;
    w.WriteEnumField(proto::kFieldType,
                     static_cast<std::int32_t>(HelperMessageType::Ready));
    w.WriteUint64Field(proto::kFieldTimestamp, clock());
    return w.take();
}

std::vector<std::uint8_t> EncodeError(std::string_view message, ClockFn clock) {
    Writer w;
    w.WriteEnumField(proto::kFieldType,
                     static_cast<std::int32_t>(HelperMessageType::Error));
    if (!message.empty()) {
        w.WriteStringField(proto::kFieldErrorMessage, message);
    }
    w.WriteUint64Field(proto::kFieldTimestamp, clock());
    return w.take();
}

// Room for the tags, lengths and scalar fields around a payload.
constexpr std::size_t kEnvelopeOverhead = 64;

// HelperMessage whose only sub-message is head + `data_len` payload bytes +
// tail. Composed in one buffer so a large payload is copied exactly once.
// With a null `data` the payload is left as zeros; `data_pos` (optional)
// receives its position.
static std::vector<std::uint8_t> EncodeEnvelope(HelperMessageType   type,
                                                std::uint32_t       sub_field,
                                                const Writer&       head,
                                                const std::uint8_t* data,
                                                std::size_t         data_len,
                                                const Writer&       tail,
                                                ClockFn             clock,
                                                std::size_t*        data_pos = nullptr) {
    const std::size_t sub_len = head.bytes().size() + data_len + tail.bytes().size();
    Writer            w;
    w.Reserve(sub_len + kEnvelopeOverhead);
    w.WriteEnumField(proto::kFieldType, static_cast<std::int32_t>(type));
    w.WriteTag(sub_field, WireType::LengthDelim);
    w.WriteVarint(sub_len);
    w.WriteRaw(head.bytes().data(), head.bytes().size());
    if (data_pos != nullptr) *data_pos = w.bytes().size();
    if (data != nullptr) {
        w.WriteRaw(data, data_len);
    } else {
        w.WriteZeros(data_len);
    }
    w.WriteRaw(tail.bytes().data(), tail.bytes().size());
    w.WriteUint64Field(proto::kFieldTimestamp, clock());
    return w.take();
}

// CLIPBOARD_CHANGED with an in-memory payload (text or image).
static std::vector<std::uint8_t> EncodeClipboardChangedPayload(ClipboardContentType content_type,
                                                               const std::uint8_t*  payload,
                                                               std::size_t          len,
                                                               std::string_view     content_hash,
                                                               ClockFn              clock) {
    Writer head;
    head.WriteEnumField(proto::kCDFieldContentType, static_cast<std::int32_t>(content_type));
    if (len > 0) {
        head.WriteTag(proto::kCDFieldPayload, WireType::LengthDelim);
        head.WriteVarint(len);
    }
    Writer tail;
    tail.WriteStringField(proto::kCDFieldContentHash, content_hash);
    return EncodeEnvelope(HelperMessageType::ClipboardChanged, proto::kFieldClipboardData,
                          head, payload, len, tail, clock);
}

std::vector<std::uint8_t> EncodeClipboardChangedText(std::string_view utf8_payload,
                                                     std::string_view content_hash,
                                                     ClockFn          clock) {
    return EncodeClipboardChangedPayload(
        ClipboardContentType::Text, reinterpret_cast<const std::uint8_t*>(utf8_payload.data()),
        utf8_payload.size(), content_hash, clock);
}

std::vector<std::uint8_t> EncodeClipboardChangedImage(const std::vector<std::uint8_t>& png,
                                                      std::string_view content_hash,
                                                      ClockFn          clock) {
    return EncodeClipboardChangedPayload(ClipboardContentType::Image, png.data(), png.size(),
                                         content_hash, clock);
}

std::vector<std::uint8_t> EncodeDataRequest(std::string_view             content_hash,
                                            proto::ClipboardContentType content_type,
                                            ClockFn                      clock) {
    Writer inner;
    if (!content_hash.empty()) {
        inner.WriteStringField(proto::kReqFieldContentHash, content_hash);
    }
    inner.WriteEnumField(proto::kReqFieldContentType,
                         static_cast<std::int32_t>(content_type));

    Writer w;
    w.WriteEnumField(proto::kFieldType,
                     static_cast<std::int32_t>(HelperMessageType::DataRequest));
    w.WriteSubMessageField(proto::kFieldDataRequest, inner.take());
    w.WriteUint64Field(proto::kFieldTimestamp, clock());
    return w.take();
}

static std::vector<std::uint8_t> EncodeLocalFileMetadata(const LocalFileMetadata& f) {
    Writer w;
    w.WriteStringField(proto::kFMFieldFileId, f.file_id);
    w.WriteStringField(proto::kFMFieldFilename, f.filename);
    w.WriteStringField(proto::kFMFieldRelativePath, f.relative_path);
    w.WriteUint64Field(proto::kFMFieldFileSize, f.file_size);
    w.WriteBoolField(proto::kFMFieldIsDirectory, f.is_directory);
    return w.take();
}

std::vector<std::uint8_t> EncodeClipboardChangedFiles(const std::vector<LocalFileMetadata>& files,
                                                      std::string_view content_hash,
                                                      ClockFn          clock) {
    Writer inner;
    inner.WriteEnumField(proto::kCDFieldContentType,
                         static_cast<std::int32_t>(ClipboardContentType::Files));
    if (!content_hash.empty()) {
        inner.WriteStringField(proto::kCDFieldContentHash, content_hash);
    }
    for (const auto& f : files) {
        inner.WriteSubMessageField(proto::kCDFieldFiles, EncodeLocalFileMetadata(f));
    }
    return EncodeEnvelope(HelperMessageType::ClipboardChanged, proto::kFieldClipboardData,
                          inner, nullptr, 0, Writer{}, clock);
}

static std::vector<std::uint8_t> EncodeFileChunk(std::string_view    transfer_id,
                                                 std::string_view    file_id,
                                                 std::uint64_t       offset,
                                                 const std::uint8_t* data,
                                                 std::size_t         data_len,
                                                 bool                is_last,
                                                 std::string_view    error_msg,
                                                 ClockFn             clock,
                                                 std::size_t*        data_pos) {
    Writer head;
    head.WriteStringField(proto::kFCDataFieldTransferId, transfer_id);
    head.WriteStringField(proto::kFCDataFieldFileId, file_id);
    head.WriteUint64Field(proto::kFCDataFieldOffset, offset);
    if (data_len > 0) {
        head.WriteTag(proto::kFCDataFieldData, WireType::LengthDelim);
        head.WriteVarint(data_len);
    }
    Writer tail;
    tail.WriteBoolField(proto::kFCDataFieldIsLast, is_last);
    tail.WriteStringField(proto::kFCDataFieldError, error_msg);
    return EncodeEnvelope(HelperMessageType::FileChunkData, proto::kFieldFileChunkData,
                          head, data, data_len, tail, clock, data_pos);
}

std::vector<std::uint8_t> EncodeFileChunkData(std::string_view    transfer_id,
                                              std::string_view    file_id,
                                              std::uint64_t       offset,
                                              const std::uint8_t* data,
                                              std::size_t         data_len,
                                              bool                is_last,
                                              std::string_view    error_msg,
                                              ClockFn             clock) {
    if (data == nullptr) data_len = 0;
    return EncodeFileChunk(transfer_id, file_id, offset, data, data_len, is_last, error_msg,
                           clock, nullptr);
}

std::vector<std::uint8_t> EncodeFileChunkFrame(std::string_view transfer_id,
                                               std::string_view file_id,
                                               std::uint64_t    offset,
                                               std::size_t      data_len,
                                               bool             is_last,
                                               std::size_t&     data_pos,
                                               ClockFn          clock) {
    return EncodeFileChunk(transfer_id, file_id, offset, nullptr, data_len, is_last,
                           /*error_msg=*/"", clock, &data_pos);
}

// ─── Decoders ────────────────────────────────────────────────────────────

bool ParseHelperMessage(const std::vector<std::uint8_t>& in,
                        ParsedHelperMessage&             out) {
    out = {};
    Reader r(in);
    while (!r.eof()) {
        std::uint32_t field = 0;
        WireType      wire  = WireType::Varint;
        if (!r.ReadTag(field, wire)) return false;
        if (field == proto::kFieldType && wire == WireType::Varint) {
            std::uint64_t v = 0;
            if (!r.ReadVarint(v)) return false;
            out.type = static_cast<HelperMessageType>(static_cast<std::int32_t>(v));
        } else if (field == proto::kFieldClipboardData && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.clipboard_data_ptr, out.clipboard_data_len)) return false;
        } else if (field == proto::kFieldAnnouncement && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.announcement_ptr, out.announcement_len)) return false;
        } else if (field == proto::kFieldProvideData && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.provide_data_ptr, out.provide_data_len)) return false;
        } else if (field == proto::kFieldFileChunkRequest && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.file_chunk_request_ptr, out.file_chunk_request_len)) return false;
        } else if (field == proto::kFieldFileChunkData && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.file_chunk_data_ptr, out.file_chunk_data_len)) return false;
        } else {
            // Unknown field — proto3 says skip and keep going.
            if (!r.SkipField(wire)) return false;
        }
    }
    return true;
}

bool ParseClipboardData(const std::uint8_t*  data,
                        std::size_t          len,
                        ParsedClipboardData& out) {
    out = {};
    Reader r(data, len);
    while (!r.eof()) {
        std::uint32_t field = 0;
        WireType      wire  = WireType::Varint;
        if (!r.ReadTag(field, wire)) return false;
        if (field == proto::kCDFieldContentType && wire == WireType::Varint) {
            std::uint64_t v = 0;
            if (!r.ReadVarint(v)) return false;
            out.content_type = static_cast<ClipboardContentType>(static_cast<std::int32_t>(v));
        } else if (field == proto::kCDFieldPayload && wire == WireType::LengthDelim) {
            if (!r.ReadLengthDelim(out.payload_ptr, out.payload_len)) return false;
        } else if (field == proto::kCDFieldContentHash && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.content_hash.assign(reinterpret_cast<const char*>(p), n);
        } else if (field == proto::kCDFieldTransferId && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.transfer_id.assign(reinterpret_cast<const char*>(p), n);
        } else {
            if (!r.SkipField(wire)) return false;
        }
    }
    return true;
}

bool ParseAnnouncement(const std::uint8_t* data,
                       std::size_t         len,
                       ParsedAnnouncement& out) {
    out = {};
    Reader r(data, len);
    while (!r.eof()) {
        std::uint32_t field = 0;
        WireType      wire  = WireType::Varint;
        if (!r.ReadTag(field, wire)) return false;
        if (field == proto::kAnnFieldContentType && wire == WireType::Varint) {
            std::uint64_t v = 0;
            if (!r.ReadVarint(v)) return false;
            out.content_type = static_cast<ClipboardContentType>(static_cast<std::int32_t>(v));
        } else if (field == proto::kAnnFieldContentHash && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.content_hash.assign(reinterpret_cast<const char*>(p), n);
        } else if (field == proto::kAnnFieldTransferId && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.transfer_id.assign(reinterpret_cast<const char*>(p), n);
        } else {
            if (!r.SkipField(wire)) return false;
        }
    }
    return true;
}

bool ParseProvideData(const std::uint8_t* data,
                      std::size_t         len,
                      ParsedProvideData&  out) {
    out = {};
    Reader r(data, len);
    while (!r.eof()) {
        std::uint32_t field = 0;
        WireType      wire  = WireType::Varint;
        if (!r.ReadTag(field, wire)) return false;
        if (field == proto::kPDFieldContentHash && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.content_hash.assign(reinterpret_cast<const char*>(p), n);
        } else if (field == proto::kPDFieldData && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.data.assign(p, p + n);
        } else {
            if (!r.SkipField(wire)) return false;
        }
    }
    return true;
}

bool ParseFileChunkRequest(const std::uint8_t*     data,
                           std::size_t             len,
                           ParsedFileChunkRequest& out) {
    out = {};
    Reader r(data, len);
    while (!r.eof()) {
        std::uint32_t field = 0;
        WireType      wire  = WireType::Varint;
        if (!r.ReadTag(field, wire)) return false;
        if (field == proto::kFCReqFieldTransferId && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.transfer_id.assign(reinterpret_cast<const char*>(p), n);
        } else if (field == proto::kFCReqFieldFileId && wire == WireType::LengthDelim) {
            const std::uint8_t* p = nullptr;
            std::size_t         n = 0;
            if (!r.ReadLengthDelim(p, n)) return false;
            out.file_id.assign(reinterpret_cast<const char*>(p), n);
        } else if (field == proto::kFCReqFieldOffset && wire == WireType::Varint) {
            std::uint64_t v = 0;
            if (!r.ReadVarint(v)) return false;
            out.offset = v;
        } else if (field == proto::kFCReqFieldSize && wire == WireType::Varint) {
            std::uint64_t v = 0;
            if (!r.ReadVarint(v)) return false;
            // proto3 uint32 parsers truncate a wider varint to 32 bits.
            out.size = static_cast<std::uint32_t>(v);
        } else {
            if (!r.SkipField(wire)) return false;
        }
    }
    return true;
}

}  // namespace leviathan::clipboard_helper::dispatch_codec
