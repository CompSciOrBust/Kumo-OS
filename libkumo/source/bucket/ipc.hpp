#pragma once

#include <switch.h>
#include <bucket/wire.hpp>
#include <cstddef>
#include <cstdint>

namespace bucket::client {

// Each Result is the CMIF result; when it succeeds, inspect reply.error.
Result Connect(Service &root);

Result GetProtocol(Service &root, wire::Protocol &protocol);

Result OpenBucket(Service &root, const void *name, std::size_t size, Service &bucket);

Result Stat(Service &bucket, const void *key, std::size_t key_size, void *output, std::size_t capacity,
            wire::Reply &reply);

Result BeginRead(Service &bucket, const void *key, std::size_t key_size, const void *revision,
                 std::size_t revision_size, wire::ReadOptions options, void *metadata, std::size_t capacity,
                 wire::Reply &reply, Service &stream);

Result Read(Service &stream, void *output, std::size_t capacity, wire::Reply &reply);

Result BeginWrite(Service &bucket, const void *key, std::size_t key_size, const void *content_type,
                  std::size_t type_size, const void *revision, std::size_t revision_size,
                  wire::WriteOptions options, Service &stream);

Result Write(Service &stream, const void *data, std::size_t size, wire::Reply &reply);

Result CloseRead(Service &stream);

Result AbortWrite(Service &stream);

Result Commit(Service &stream, void *metadata, std::size_t capacity, wire::Reply &reply);

Result Delete(Service &bucket, const void *key, std::size_t key_size, const void *revision,
              std::size_t revision_size, wire::Reply &reply);

Result List(Service &bucket, const void *prefix, std::size_t prefix_size, const void *token,
            std::size_t token_size, wire::ListOptions options, void *output, std::size_t capacity,
            wire::Reply &reply);

// Reply bytes_written and count are the URL and header byte lengths.
// The optional header is a single "name: value" line. Neither output is NUL-terminated.
Result PresignDownload(Service &bucket, const void *key, std::size_t key_size, std::uint32_t expires_in,
                       void *url, std::size_t url_capacity, void *header, std::size_t header_capacity,
                       wire::Reply &reply);

Result PresignUpload(Service &bucket, const void *key, std::size_t key_size, std::uint32_t expires_in,
                     void *url, std::size_t url_capacity, void *header, std::size_t header_capacity,
                     wire::Reply &reply);

Result PresignUploadAllowOverwrite(Service &bucket, const void *key, std::size_t key_size,
                                  std::uint32_t expires_in, void *url, std::size_t url_capacity,
                                  void *header, std::size_t header_capacity, wire::Reply &reply);
} // namespace bucket::client
