#pragma once

#include <kumo/bucket.h>
#include <kumo/detail_handle.hpp>
#include <span>
#include <string_view>

namespace kumo {
class BucketReader : private detail::OwnedHandle<::BucketReader, bucketReaderClose> {
public:
    Result Read(std::span<std::byte> buffer, BucketReadResult &out) {
        return bucketRead(&handle_, buffer.data(), buffer.size(), &out);
    }

private:
    friend class Bucket;
};

class BucketWriter : private detail::OwnedHandle<::BucketWriter, bucketWriterClose> {
public:
    Result Write(std::span<const std::byte> buffer) {
        return bucketWrite(&handle_, buffer.data(), buffer.size());
    }
    Result Commit(std::span<std::byte> metadata, BucketObjectInfo &out, size_t *required_size = nullptr) {
        return bucketCommit(&handle_, metadata.data(), metadata.size(), &out, required_size);
    }
    Result Abort() { return bucketAbortWrite(&handle_); }

private:
    friend class Bucket;
};

class Bucket : private detail::OwnedHandle<::Bucket, bucketClose> {
public:
    void Close() { bucketClose(&handle_); }

    Result Stat(std::string_view key, std::span<std::byte> buffer, BucketObjectInfo &out,
                size_t *required_size = nullptr);
    Result BeginRead(std::string_view key, std::span<std::byte> buffer, BucketObjectInfo &info,
                     BucketReader &out, BucketReadRange range = {0, UINT64_MAX},
                     std::string_view revision = {});
    Result BeginWrite(std::string_view key, u64 size, BucketWriter &out,
                      BucketWriteCondition condition = BucketCreateOnly, std::string_view type = {},
                      std::string_view revision = {});
    Result Delete(std::string_view key, std::string_view revision = {});
    Result List(std::span<std::byte> buffer, BucketPage &out, std::string_view prefix = {},
                std::string_view token = {}, u32 limit = 128, size_t *required_size = nullptr);
    Result Presign(std::string_view key, BucketPresignMode mode, u32 seconds,
                   std::span<char> url, std::span<char> header, BucketSignedRequest &out);

private:
    friend Result bucketOpen(std::string_view name, Bucket &out);
};

Result bucketOpen(std::string_view name, Bucket &out);
Result bucketUpload(std::string_view name, std::string_view key, std::string_view type,
                    std::span<const std::byte> data);
Result bucketDownload(std::string_view name, std::string_view key, std::span<std::byte> data);
} // namespace kumo
