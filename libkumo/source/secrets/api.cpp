#include <kumo/secrets.hpp>
#include <secrets/client.hpp>
#include <cstring>

#include "../session.hpp"

namespace {
using namespace kumo::detail;

Result Begin(std::string_view alias, SecretRequest *out) {
    if (!out || serviceIsActive(&out->operation) || alias.empty() ||
        alias.size() > secrets::MaxAliasBytes || alias.find('\0') != std::string_view::npos)
        return BadInput;
    LocalSession root;
    const Result open = secrets::client::Connect(root.session);
    if (R_FAILED(open))
        return open;
    SecretRequest request{};
    const Result rc = secrets::client::BeginGet(root.session, alias, request.operation, request.ready);
    if (R_SUCCEEDED(rc))
        *out = request;
    return rc;
}
} // namespace

Result secretsBeginGet(const char *alias, SecretRequest *out) {
    return Begin(BoundedText(alias, secrets::MaxAliasBytes), out);
}

Event *secretsGetEvent(SecretRequest *request) {
    return request && serviceIsActive(&request->operation) ? &request->ready : nullptr;
}

Result secretsWait(SecretRequest *request, u64 timeout_ns) {
    auto *event = secretsGetEvent(request);
    return event ? eventWait(event, timeout_ns) : BadInput;
}

Result secretsRead(SecretRequest *request, void *buffer, size_t capacity, SecretReadResult *out) {
    if (!secretsGetEvent(request) || !out || (!buffer && capacity))
        return BadInput;
    secrets::ReadReply reply{};
    const Result rc = secrets::client::GetResult(request->operation,
        {static_cast<std::byte *>(buffer), capacity}, reply);
    if (R_FAILED(rc))
        return rc;
    if (reply.status > secrets::Status::Consumed ||
        (reply.status == secrets::Status::Ok && reply.size > capacity))
        return BadReply;
    *out = {static_cast<SecretsStatus>(reply.status),
            reply.status == secrets::Status::Ok ? reply.size : 0,
            reply.status == secrets::Status::BufferTooSmall ? reply.size : 0};
    return 0;
}

void secretsClose(SecretRequest *request) {
    if (secretsGetEvent(request)) {
        serviceClose(&request->operation);
        eventClose(&request->ready);
        *request = {};
    }
}

Result secretsGet(const char *alias, void *buffer, size_t capacity, u64 timeout_ns, SecretReadResult *out) {
    if (!out || (!buffer && capacity))
        return BadInput;
    SecretRequest request{};
    Result rc = secretsBeginGet(alias, &request);
    if (R_SUCCEEDED(rc))
        rc = secretsWait(&request, timeout_ns);
    if (R_SUCCEEDED(rc))
        rc = secretsRead(&request, buffer, capacity, out);
    secretsClose(&request);
    return rc;
}

Result secretsGetText(const char *alias, char *buffer, size_t capacity, u64 timeout_ns, SecretReadResult *out) {
    if (!out || (!buffer && capacity))
        return BadInput;
    const Result rc = secretsGet(alias, buffer, capacity ? capacity - 1 : 0, timeout_ns, out);
    if (R_FAILED(rc))
        return rc;
    if (out->status == SecretsBufferTooSmall) {
        ++out->required_bytes;
        return 0;
    }
    if (out->status != SecretsOk)
        return 0;

    if (!capacity) {
        *out = {SecretsBufferTooSmall, 0, 1};
        return 0;
    }
    if (out->bytes_written && std::memchr(buffer, '\0', out->bytes_written)) {
        volatile char *bytes = buffer;
        for (size_t i = 0; i < out->bytes_written; ++i)
            bytes[i] = '\0';
        *out = {SecretsInvalidResponse, 0, 0};
        return 0;
    }
    buffer[out->bytes_written] = '\0';
    out->required_bytes = out->bytes_written + 1;
    return 0;
}

Result kumo::SecretRequest::BeginGet(std::string_view alias) {
    return Begin(alias, &handle_);
}

Result secretsGetProtocol(SecretsProtocol *out) {
    if (!out)
        return BadInput;
    LocalSession root;
    const Result open = secrets::client::Connect(root.session);
    if (R_FAILED(open))
        return open;
    secrets::Protocol reply{};
    const Result rc = secrets::client::GetProtocol(root.session, reply);
    if (R_SUCCEEDED(rc))
        *out = {reply.major, reply.minor, reply.max_alias_bytes, reply.max_value_bytes};
    return rc;
}
