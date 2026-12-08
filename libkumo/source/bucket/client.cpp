#include <kumo/bucket.hpp>

#include "ipc.hpp"
#include <bucket/protocol.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace {
static_assert(BucketErrorBufferTooSmall == static_cast<u32>(bucket::Error::BufferTooSmall));
static_assert(BucketErrorOutcomeUnknown == static_cast<u32>(bucket::Error::OutcomeUnknown));
static_assert(BucketCommitBufferSize == 20 + bucket::MaxKey + bucket::MaxContentType + bucket::MaxRevision);
static_assert(BucketMaxKeyBytes == bucket::MaxKey && BucketMaxRevisionBytes == bucket::MaxRevision);
static_assert(BucketMaxBlockBytes == bucket::MaxBlock);
static_assert(BucketMaxSignedUrlBytes == bucket::MaxSignedUrl &&
              BucketMaxSignedHeaderBytes == bucket::MaxSignedHeader);

Mutex root_mutex;
Service root_session;
unsigned root_users;

class RootLock {
public:
    RootLock() { mutexLock(&root_mutex); }
    ~RootLock() { mutexUnlock(&root_mutex); }

    RootLock(const RootLock &) = delete;
    RootLock &operator=(const RootLock &) = delete;
};

Result Open(std::string_view name, Bucket *out) {
    if (!out || serviceIsActive(&out->session) || name.empty() ||
        name.size() > bucket::MaxLogicalName || name.find('\0') != std::string_view::npos) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    const RootLock lock;
    if (!root_users)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    Service session{};
    const Result rc = bucket::client::OpenBucket(root_session, name.data(), name.size(), session);
    if (R_SUCCEEDED(rc))
        out->session = session;
    return rc;
}
std::string_view BoundedText(const char *text, size_t maximum) {
    if (!text)
        return {};
    size_t size = 0;
    while (size <= maximum && text[size])
        ++size;
    return {text, size};
}

Result DecodeMetadata(const void *buffer, size_t available, BucketObjectInfo *out, size_t *used) {
    constexpr size_t header_size = sizeof(u64) + 3 * sizeof(u32);
    if (available < header_size)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);

    const auto *bytes = static_cast<const char *>(buffer);
    u64 size;
    u32 lengths[3];
    std::memcpy(&size, bytes, sizeof(size));
    std::memcpy(lengths, bytes + sizeof(size), sizeof(lengths));
    if (header_size + u64{lengths[0]} + lengths[1] + lengths[2] > available)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);

    const char *name = bytes + header_size;
    const char *type = name + lengths[0];
    const char *revision = type + lengths[1];
    *out = {size, {name, lengths[0]}, {type, lengths[1]}, {revision, lengths[2]}};
    *used = header_size + size_t{lengths[0]} + lengths[1] + lengths[2];
    return 0;
}

Result ReplyStatus(Result rc, const bucket::wire::Reply &reply) {
    return R_SUCCEEDED(rc) && reply.error ? BUCKET_RESULT(reply.error) : rc;
}

Result MetadataReply(const bucket::wire::Reply &reply, const void *buffer, size_t capacity,
                     BucketObjectInfo *out, size_t *required_size) {
    const Result status = ReplyStatus(0, reply);
    if (status == BUCKET_RESULT_BUFFER_TOO_SMALL && required_size)
        *required_size = reply.bytes_written;
    if (R_FAILED(status))
        return status;
    if (reply.bytes_written > capacity)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);
    BucketObjectInfo info{};
    size_t used;
    const Result rc = DecodeMetadata(buffer, reply.bytes_written, &info, &used);
    if (R_FAILED(rc) || used != reply.bytes_written)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);
    *out = info;
    if (required_size)
        *required_size = used;
    return 0;
}

Result Stat(Bucket *bucket, std::string_view key, void *buffer, size_t capacity,
            BucketObjectInfo *out, size_t *required_size) {
    if (!bucket || !serviceIsActive(&bucket->session) || !out || (!buffer && capacity) ||
        key.empty() || key.size() > bucket::MaxKey || key.find('\0') != std::string_view::npos) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    bucket::wire::Reply reply{};
    const Result rc = bucket::client::Stat(bucket->session, key.data(), key.size(), buffer,
                                           capacity, reply);
    if (R_FAILED(rc))
        return rc;
    return MetadataReply(reply, buffer, capacity, out, required_size);
}
} // namespace

Result bucketInitialize() {
    const RootLock lock;
    if (root_users == std::numeric_limits<unsigned>::max())
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (!root_users) {
        const Result rc = bucket::client::Connect(root_session);
        if (R_FAILED(rc))
            return rc;
    }
    ++root_users;
    return 0;
}

void bucketExit() {
    const RootLock lock;
    if (root_users && --root_users == 0)
        serviceClose(&root_session);
}

Result bucketGetProtocol(BucketProtocol *out) {
    if (!out)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    const RootLock lock;
    if (!root_users)
        return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);

    bucket::wire::Protocol protocol{};
    const Result rc = bucket::client::GetProtocol(root_session, protocol);
    if (R_SUCCEEDED(rc))
        *out = {protocol.major, protocol.minor, protocol.max_block, protocol.max_key};
    return rc;
}

Result bucketOpen(const char *name, Bucket *out) {
    return Open(BoundedText(name, bucket::MaxLogicalName), out);
}

void bucketClose(Bucket *bucket) {
    if (bucket && serviceIsActive(&bucket->session))
        serviceClose(&bucket->session);
}

Result kumo::bucketOpen(std::string_view name, kumo::Bucket &out) {
    return Open(name, &out.handle_);
}

Result bucketStat(Bucket *bucket, const char *key, void *buffer, size_t capacity,
                  BucketObjectInfo *out, size_t *required_size) {
    return Stat(bucket, BoundedText(key, bucket::MaxKey), buffer, capacity, out, required_size);
}

Result kumo::Bucket::Stat(std::string_view key, std::span<std::byte> buffer, BucketObjectInfo &out,
                          size_t *required_size) {
    return ::Stat(&handle_, key, buffer.data(), buffer.size(), &out, required_size);
}

namespace {
constexpr Result BadInput = MAKERESULT(Module_Libnx, LibnxError_BadInput);
constexpr Result BadReply = MAKERESULT(Module_Libnx, LibnxError_IoError);

template <class Handle>
bool Active(Handle *handle) {
    return handle && serviceIsActive(&handle->session);
}

bool ValidText(std::string_view text, size_t limit, bool optional = false) {
    return (optional || !text.empty()) && text.size() <= limit &&
           text.find('\0') == std::string_view::npos;
}
} // namespace

namespace {
Result BeginRead(Bucket *bucket, std::string_view name, std::string_view rev, BucketReadRange range,
                 void *buffer, size_t capacity, BucketObjectInfo *info, BucketReader *out) {
    if (!Active(bucket) || !out || Active(out) || !info || (!buffer && capacity) ||
        !ValidText(name, bucket::MaxKey) || !ValidText(rev, bucket::MaxRevision, true))
        return BadInput;

    Service session{};
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::BeginRead(bucket->session, name.data(), name.size(), rev.data(),
        rev.size(), {range.offset, range.length, 0, 0}, buffer, capacity, reply, session);
    if (R_FAILED(rc))
        return rc;
    const Result decoded = MetadataReply(reply, buffer, capacity, info, nullptr);
    if (R_FAILED(decoded)) {
        serviceClose(&session);
        return decoded;
    }
    out->session = session;
    return 0;
}
} // namespace

Result bucketRead(BucketReader *reader, void *buffer, size_t capacity, BucketReadResult *out) {
    if (!Active(reader) || !buffer || !capacity || capacity > bucket::MaxBlock || !out)
        return BadInput;
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::Read(reader->session, buffer, capacity, reply);
    const Result result = ReplyStatus(rc, reply);
    if (R_FAILED(result))
        return result;
    if (reply.bytes_written > capacity)
        return BadReply;
    *out = {reply.bytes_written, (reply.flags & 1) != 0};
    return 0;
}

void bucketReaderClose(BucketReader *reader) {
    if (Active(reader))
        serviceClose(&reader->session);
}

namespace {
Result BeginWrite(Bucket *bucket, std::string_view name, std::string_view mime, std::string_view rev,
                  u64 size, BucketWriteCondition condition, BucketWriter *out) {
    if (!Active(bucket) || !out || Active(out) || !ValidText(name, bucket::MaxKey) ||
        !ValidText(mime, bucket::MaxContentType, true) || !ValidText(rev, bucket::MaxRevision, true) ||
        condition < BucketReplace || condition > BucketMatchRevision)
        return BadInput;
    Service session{};
    const Result rc = bucket::client::BeginWrite(bucket->session, name.data(), name.size(),
        mime.data(), mime.size(), rev.data(), rev.size(), {size, static_cast<u32>(condition), 0}, session);
    if (R_SUCCEEDED(rc))
        out->session = session;
    return rc;
}
} // namespace

Result bucketWrite(BucketWriter *writer, const void *data, size_t size) {
    if (!Active(writer) || !data || !size || size > bucket::MaxBlock)
        return BadInput;
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::Write(writer->session, data, size, reply);
    return ReplyStatus(rc, reply);
}

Result bucketCommit(BucketWriter *writer, void *buffer, size_t capacity, BucketObjectInfo *out,
                    size_t *required_size) {
    if (!Active(writer) || !out || (!buffer && capacity))
        return BadInput;
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::Commit(writer->session, buffer, capacity, reply);
    return R_FAILED(rc) ? rc : MetadataReply(reply, buffer, capacity, out, required_size);
}

Result bucketAbortWrite(BucketWriter *writer) {
    return Active(writer) ? bucket::client::AbortWrite(writer->session) : BadInput;
}

void bucketWriterClose(BucketWriter *writer) {
    if (Active(writer))
        serviceClose(&writer->session);
}

namespace {
Result Delete(Bucket *bucket, std::string_view name, std::string_view rev) {
    if (!Active(bucket) || !ValidText(name, bucket::MaxKey) ||
        !ValidText(rev, bucket::MaxRevision, true))
        return BadInput;
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::Delete(bucket->session, name.data(), name.size(), rev.data(),
                                             rev.size(), reply);
    return ReplyStatus(rc, reply);
}
} // namespace

namespace {
Result List(Bucket *bucket, std::string_view filter, std::string_view continuation, u32 limit,
             void *buffer, size_t capacity, BucketPage *out, size_t *required_size) {
    if (!Active(bucket) || !out || (!buffer && capacity) || !ValidText(filter, bucket::MaxKey, true) ||
        !ValidText(continuation, bucket::MaxContinuation, true))
        return BadInput;
    bucket::wire::Reply reply{};
    const Result rc = bucket::client::List(bucket->session, filter.data(), filter.size(),
        continuation.data(), continuation.size(), {limit, 0}, buffer, capacity, reply);
    const Result status = ReplyStatus(rc, reply);
    if (status == BUCKET_RESULT_BUFFER_TOO_SMALL && required_size)
        *required_size = reply.bytes_written;
    if (R_FAILED(status))
        return status;
    if (reply.bytes_written > capacity || reply.bytes_written < sizeof(u32) ||
        reply.count > bucket::MaxListEntries)
        return BadReply;

    const auto *data = static_cast<const char *>(buffer);
    u32 token_size;
    std::memcpy(&token_size, data, sizeof(token_size));
    if (token_size > reply.bytes_written - sizeof(token_size) || token_size > bucket::MaxContinuation)
        return BadReply;
    const BucketPage page{{data + sizeof(token_size), token_size}, data + sizeof(token_size) + token_size,
                          reply.bytes_written - sizeof(token_size) - token_size, reply.count};
    auto check = page;
    BucketObjectInfo entry{};
    while (check.remaining) {
        if (!bucketPageNext(&check, &entry))
            return BadReply;
    }
    if (check.entries_size)
        return BadReply;
    *out = page;
    if (required_size)
        *required_size = reply.bytes_written;
    return 0;
}
} // namespace

bool bucketPageNext(BucketPage *page, BucketObjectInfo *out) {
    if (!page || !out || !page->remaining || !page->entries)
        return false;
    size_t used;
    if (R_FAILED(DecodeMetadata(page->entries, page->entries_size, out, &used)))
        return false;
    page->entries += used;
    page->entries_size -= used;
    --page->remaining;
    return true;
}

namespace {
Result Presign(Bucket *bucket, std::string_view name, BucketPresignMode mode, u32 seconds,
                char *url, size_t url_capacity, char *header, size_t header_capacity, BucketSignedRequest *out) {
    if (!Active(bucket) || !out || (!url && url_capacity) || (!header && header_capacity) ||
        !ValidText(name, bucket::MaxKey) || mode < BucketDownload || mode > BucketUploadAllowOverwrite)
        return BadInput;
    constexpr auto operations = std::array{bucket::client::PresignDownload, bucket::client::PresignUpload,
                                           bucket::client::PresignUploadAllowOverwrite};
    bucket::wire::Reply reply{};
    const Result rc = operations[mode](bucket->session, name.data(), name.size(), seconds, url,
                                        url_capacity, header, header_capacity, reply);
    const Result status = ReplyStatus(rc, reply);
    if (status == BUCKET_RESULT_BUFFER_TOO_SMALL)
        *out = {{nullptr, reply.bytes_written}, {nullptr, reply.count}};
    if (R_FAILED(status))
        return status;
    if (reply.bytes_written > url_capacity || reply.count > header_capacity)
        return BadReply;
    *out = {{url, reply.bytes_written}, {header, reply.count}};
    return 0;
}
} // namespace

namespace {
std::string_view View(BucketTextView value) {
    return value.size ? std::string_view(value.data, value.size) : std::string_view{};
}

bool ValidView(BucketTextView value) {
    return value.data || !value.size;
}
} // namespace

Result bucketBeginRead(Bucket *bucket, const char *key, BucketTextView revision, BucketReadRange range,
                       void *buffer, size_t capacity, BucketObjectInfo *info, BucketReader *out) {
    return ValidView(revision) ? BeginRead(bucket, BoundedText(key, bucket::MaxKey), View(revision),
                                           range, buffer, capacity, info, out) : BadInput;
}

Result bucketBeginWrite(Bucket *bucket, const char *key, const char *type, BucketTextView revision,
                        u64 size, BucketWriteCondition condition, BucketWriter *out) {
    return ValidView(revision) ? BeginWrite(bucket, BoundedText(key, bucket::MaxKey),
        BoundedText(type, bucket::MaxContentType), View(revision), size, condition, out) : BadInput;
}

Result kumo::bucketUpload(std::string_view name, std::string_view key, std::string_view type,
                          std::span<const std::byte> remaining) {
    if (remaining.size() > bucket::MaxObjectBytes)
        return BadInput;
    Result rc = bucketInitialize();
    if (R_FAILED(rc))
        return rc;

    ::Bucket bucket{};
    ::BucketWriter writer{};
    rc = Open(name, &bucket);
    if (R_SUCCEEDED(rc)) {
        rc = BeginWrite(&bucket, key, type, {}, remaining.size(), BucketCreateOnly, &writer);
        while (R_SUCCEEDED(rc) && !remaining.empty()) {
            const size_t size = std::min(remaining.size(), size_t{BucketMaxBlockBytes});
            rc = bucketWrite(&writer, remaining.data(), size);
            remaining = remaining.subspan(size);
        }
        if (R_SUCCEEDED(rc)) {
            std::byte metadata[BucketCommitBufferSize];
            BucketObjectInfo info{};
            rc = bucketCommit(&writer, metadata, sizeof(metadata), &info, nullptr);
        }
    }

    bucketWriterClose(&writer);
    bucketClose(&bucket);
    bucketExit();
    return rc;
}

Result bucketUpload(const char *name, const char *key, const char *type, const void *data, size_t size) {
    if (!data && size)
        return BadInput;
    return kumo::bucketUpload(BoundedText(name, bucket::MaxLogicalName), BoundedText(key, bucket::MaxKey),
                              BoundedText(type, bucket::MaxContentType),
                              {static_cast<const std::byte *>(data), size});
}

Result kumo::bucketDownload(std::string_view name, std::string_view key, std::span<std::byte> data) {
    Result rc = bucketInitialize();
    if (R_FAILED(rc))
        return rc;

    ::Bucket bucket{};
    ::BucketReader reader{};
    rc = Open(name, &bucket);
    if (R_SUCCEEDED(rc)) {
        std::byte metadata[BucketCommitBufferSize];
        BucketObjectInfo info{};
        rc = BeginRead(&bucket, key, {}, {0, UINT64_MAX}, metadata, sizeof(metadata), &info, &reader);
        if (R_SUCCEEDED(rc)) {
            if (info.size > data.size()) {
                rc = BUCKET_RESULT_BUFFER_TOO_SMALL;
            } else {
                auto remaining = data.first(static_cast<size_t>(info.size));
                while (!remaining.empty()) {
                    const size_t size = std::min(remaining.size(), size_t{BucketMaxBlockBytes});
                    BucketReadResult read{};
                    rc = bucketRead(&reader, remaining.data(), size, &read);
                    if (R_FAILED(rc))
                        break;
                    if (!read.bytes_read) {
                        rc = BadReply;
                        break;
                    }
                    remaining = remaining.subspan(read.bytes_read);
                }
            }
        }
    }

    bucketReaderClose(&reader);
    bucketClose(&bucket);
    bucketExit();
    return rc;
}

Result bucketDownload(const char *name, const char *key, void *data, size_t capacity) {
    if (!data && capacity)
        return BadInput;
    return kumo::bucketDownload(BoundedText(name, bucket::MaxLogicalName), BoundedText(key, bucket::MaxKey),
                                {static_cast<std::byte *>(data), capacity});
}

Result bucketDelete(Bucket *bucket, const char *key, BucketTextView revision) {
    return ValidView(revision) ? Delete(bucket, BoundedText(key, bucket::MaxKey), View(revision)) : BadInput;
}

Result bucketList(Bucket *bucket, const char *prefix, BucketTextView token, u32 limit,
                  void *buffer, size_t capacity, BucketPage *out, size_t *required_size) {
    return ValidView(token) ? List(bucket, BoundedText(prefix, bucket::MaxKey), View(token),
                                   limit, buffer, capacity, out, required_size) : BadInput;
}

Result bucketPresign(Bucket *bucket, const char *key, BucketPresignMode mode, u32 seconds,
                     char *url, size_t url_capacity, char *header, size_t header_capacity,
                     BucketSignedRequest *out) {
    return Presign(bucket, BoundedText(key, bucket::MaxKey), mode, seconds, url, url_capacity,
                   header, header_capacity, out);
}

Result kumo::Bucket::BeginRead(std::string_view key, std::span<std::byte> buffer,
                               BucketObjectInfo &info, kumo::BucketReader &out,
                               BucketReadRange range, std::string_view revision) {
    return ::BeginRead(&handle_, key, revision, range, buffer.data(), buffer.size(), &info, &out.handle_);
}

Result kumo::Bucket::BeginWrite(std::string_view key, u64 size, kumo::BucketWriter &out,
                                BucketWriteCondition condition, std::string_view type,
                                std::string_view revision) {
    return ::BeginWrite(&handle_, key, type, revision, size, condition, &out.handle_);
}

Result kumo::Bucket::Delete(std::string_view key, std::string_view revision) {
    return ::Delete(&handle_, key, revision);
}

Result kumo::Bucket::List(std::span<std::byte> buffer, BucketPage &out, std::string_view prefix,
                          std::string_view token, u32 limit, size_t *required_size) {
    return ::List(&handle_, prefix, token, limit, buffer.data(), buffer.size(), &out, required_size);
}

Result kumo::Bucket::Presign(std::string_view key, BucketPresignMode mode, u32 seconds,
                             std::span<char> url, std::span<char> header, BucketSignedRequest &out) {
    return ::Presign(&handle_, key, mode, seconds, url.data(), url.size(), header.data(), header.size(), &out);
}
