#include "ipc.hpp"

#include <bucket/protocol.hpp>
#include <kumo/bucket.h>
#include <cstring>

namespace bucket::client {
constexpr u32 In = SfBufferAttr_HipcMapAlias | SfBufferAttr_In;
constexpr u32 Out = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;

Result Connect(Service &root) {
    return smGetService(&root, wire::DataService);
}

Result GetProtocol(Service &root, wire::Protocol &out) {
    return serviceDispatchOut(&root, 0, out);
}

Result OpenBucket(Service &root, const void *name, size_t n, Service &bucket) {
    wire::Reply out{};
    return serviceDispatchOut(&root, 1, out, .buffer_attrs = {In}, .buffers = {{name, n}},
                              .out_num_objects = 1, .out_objects = &bucket);
}

Result Stat(Service &bucket, const void *key, size_t n, void *buffer, size_t capacity, wire::Reply &out) {
    return serviceDispatchOut(&bucket, 0, out, .buffer_attrs = {In, Out},
                              .buffers = {{key, n}, {buffer, capacity}});
}

Result BeginRead(Service &bucket, const void *key, size_t n, const void *revision, size_t r,
                 wire::ReadOptions options, void *metadata, size_t capacity, wire::Reply &out,
                 Service &stream) {
    return serviceDispatchInOut(&bucket, 1, options, out, .buffer_attrs = {In, In, Out},
                                .buffers = {{key, n}, {revision, r}, {metadata, capacity}},
                                .out_num_objects = 1, .out_objects = &stream);
}

Result Read(Service &stream, void *buffer, size_t capacity, wire::Reply &out) {
    return serviceDispatchOut(&stream, 0, out, .buffer_attrs = {Out}, .buffers = {{buffer, capacity}});
}

Result BeginWrite(Service &bucket, const void *key, size_t n, const void *type, size_t t,
                  const void *revision, size_t r, wire::WriteOptions options, Service &stream) {
    wire::Reply out{};
    return serviceDispatchInOut(&bucket, 2, options, out, .buffer_attrs = {In, In, In},
                                .buffers = {{key, n}, {type, t}, {revision, r}}, .out_num_objects = 1,
                                .out_objects = &stream);
}

Result Write(Service &stream, const void *data, size_t size, wire::Reply &out) {
    return serviceDispatchOut(&stream, 0, out, .buffer_attrs = {In}, .buffers = {{data, size}});
}

Result CloseRead(Service &stream) {
    return serviceDispatch(&stream, 1);
}

Result AbortWrite(Service &stream) {
    return serviceDispatch(&stream, 2);
}

Result Commit(Service &stream, void *metadata, size_t capacity, wire::Reply &out) {
    return serviceDispatchOut(&stream, 1, out, .buffer_attrs = {Out}, .buffers = {{metadata, capacity}});
}

Result Delete(Service &bucket, const void *key, size_t n, const void *revision, size_t r, wire::Reply &out) {
    return serviceDispatchOut(&bucket, 3, out, .buffer_attrs = {In, In},
                              .buffers = {{key, n}, {revision, r}});
}

Result List(Service &bucket, const void *prefix, size_t n, const void *token, size_t t,
            wire::ListOptions options, void *output, size_t capacity, wire::Reply &out) {
    return serviceDispatchInOut(&bucket, 4, options, out, .buffer_attrs = {In, In, Out},
                                .buffers = {{prefix, n}, {token, t}, {output, capacity}});
}

namespace {
Result Presign(Service &bucket, const void *key, size_t n, wire::PresignOptions options,
               void *url, size_t url_capacity, void *header, size_t header_capacity, wire::Reply &out) {
    return serviceDispatchInOut(&bucket, 5, options, out, .buffer_attrs = {In, Out, Out},
                                .buffers = {{key, n}, {url, url_capacity}, {header, header_capacity}});
}
} // namespace

Result PresignDownload(Service &bucket, const void *key, size_t n, std::uint32_t expires_in,
                       void *url, size_t url_capacity, void *header, size_t header_capacity,
                       wire::Reply &out) {
    return Presign(bucket, key, n, {expires_in, 0}, url, url_capacity, header, header_capacity, out);
}

Result PresignUpload(Service &bucket, const void *key, size_t n, std::uint32_t expires_in,
                     void *url, size_t url_capacity, void *header, size_t header_capacity,
                     wire::Reply &out) {
    return Presign(bucket, key, n, {expires_in, wire::PresignUpload}, url, url_capacity, header, header_capacity, out);
}

Result PresignUploadAllowOverwrite(Service &bucket, const void *key, size_t n, std::uint32_t expires_in,
                                   void *url, size_t url_capacity, void *header, size_t header_capacity,
                                   wire::Reply &out) {
    return Presign(bucket, key, n, {expires_in, wire::PresignUpload | wire::AllowOverwrite}, url, url_capacity, header, header_capacity, out);
}
} // namespace bucket::client


namespace {
using bucket::wire::ConfigCommand;

Result ConfigDispatch(ConfigCommand command, const char *data, size_t size) {
    Service service{};
    Result rc = smGetService(&service, bucket::wire::ConfigService);
    if (R_FAILED(rc))
        return rc;
    rc = serviceDispatch(&service, static_cast<u32>(command),
                         .buffer_attrs = {bucket::client::In}, .buffers = {{data, size}});
    serviceClose(&service);
    return rc;
}

Result RemoveAlias(const char *alias, ConfigCommand command) {
    const auto size = alias ? strnlen(alias, bucket::MaxLogicalName + 1) : 0;
    if (!size || size > bucket::MaxLogicalName)
        return BUCKET_RESULT(BucketErrorInvalidArgument);
    return ConfigDispatch(command, alias, size);
}
} // namespace

Result bucketConfigAdd(const char *json, size_t size, bool persistent) {
    static_assert(BucketMaxConfigBytes == bucket::wire::MaxConfigBytes);
    if (!json || !size || size > BucketMaxConfigBytes)
        return BUCKET_RESULT(BucketErrorInvalidArgument);
    return ConfigDispatch(persistent ? ConfigCommand::AddPersistent : ConfigCommand::Add, json, size);
}

Result bucketConfigRemoveBucket(const char *alias, bool persistent) {
    return RemoveAlias(alias, persistent ? ConfigCommand::RemoveBucketPersistent : ConfigCommand::RemoveBucket);
}

Result bucketConfigRemoveCredential(const char *alias, bool persistent) {
    return RemoveAlias(alias, persistent ? ConfigCommand::RemoveCredentialPersistent : ConfigCommand::RemoveCredential);
}
