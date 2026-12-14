#include <kumo/cloud_metadata.hpp>
#include <cloud_metadata/client.hpp>
#include <array>

#include "../session.hpp"

namespace {
using namespace kumo::detail;
using namespace cloud_metadata;

template <class Fetch>
Result FetchOutput(Result (*connect)(Service &), void *buffer, size_t capacity,
                   CloudMetadataOutput *out, Fetch fetch) {
    if (!out || (!buffer && capacity))
        return BadInput;
    LocalSession local;
    const Result open = connect(local.session);
    if (R_FAILED(open))
        return open;
    Output reply{};
    const Result rc = fetch(local.session, buffer, capacity, reply);
    if (R_FAILED(rc))
        return rc;
    if (reply.status == 1) {
        *out = {0, reply.required_bytes, 0};
        return CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL;
    }
    if (reply.status || reply.bytes_written > capacity)
        return BadReply;
    *out = {reply.bytes_written, reply.required_bytes, reply.extra};
    return 0;
}
} // namespace

Result cloudMetadataGetField(CloudMetadataField field, void *buffer, size_t capacity,
                             CloudMetadataOutput *out) {
    static_assert(CloudMetadataInstanceType == static_cast<int>(Field::InstanceType));
    if (field < CloudMetadataInstanceId || field > CloudMetadataInstanceType)
        return BadInput;
    return FetchOutput(client::Connect, buffer, capacity, out, [field](auto &session, auto *data,
                                                                       auto size, auto &reply) {
        return client::GetField(session, static_cast<Field>(field), data, size, reply);
    });
}

namespace {
Result GetSetting(std::string_view name, void *buffer, size_t capacity, CloudMetadataOutput *out) {
    if (!out || (!buffer && capacity) || !ValidSettingKey(name))
        return BadInput;
    const size_t payload_capacity = capacity ? capacity - 1 : 0;
    const Result rc = FetchOutput(client::ConnectSettings, buffer, payload_capacity, out,
                                  [name](auto &session, auto *data, auto size, auto &reply) {
        return client::GetSetting(session, name, data, size, reply);
    });
    if (rc == CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL)
        ++out->required_bytes;
    if (R_FAILED(rc))
        return rc;

    out->required_bytes = out->bytes_written + 1;
    if (!capacity)
        return CLOUD_METADATA_RESULT_BUFFER_TOO_SMALL;
    static_cast<char *>(buffer)[out->bytes_written] = '\0';
    return 0;
}
} // namespace

Result cloudMetadataGetSetting(const char *key, void *buffer, size_t capacity, CloudMetadataOutput *out) {
    return GetSetting(BoundedText(key, MaxSettingKeyBytes), buffer, capacity, out);
}

Result kumo::cloudMetadataGetSetting(std::string_view key, std::span<char> buffer, CloudMetadataOutput &out) {
    return GetSetting(key, buffer.data(), buffer.size(), &out);
}

Result cloudMetadataGetGcpAccessToken(void *buffer, size_t capacity, CloudMetadataOutput *out) {
    return FetchOutput(client::ConnectAuth, buffer, capacity, out, client::GetGcpAccessToken);
}

Result cloudMetadataGetAwsCredentials(void *buffer, size_t capacity, CloudMetadataOutput *out) {
    return FetchOutput(client::ConnectAuth, buffer, capacity, out, client::GetAwsCredentials);
}

Result cloudMetadataGetProvider(CloudMetadataProvider *provider, CloudMetadataDetection *detection) {
    if (!provider || !detection)
        return BadInput;
    LocalSession local;
    const Result open = client::Connect(local.session);
    if (R_FAILED(open))
        return open;
    ProviderReply reply{};
    const Result rc = client::GetProvider(local.session, reply);
    if (R_SUCCEEDED(rc)) {
        if (reply.provider > CloudMetadataAws || reply.detection > CloudMetadataInconclusive)
            return BadReply;
        *provider = static_cast<CloudMetadataProvider>(reply.provider);
        *detection = static_cast<CloudMetadataDetection>(reply.detection);
    }
    return rc;
}

Result cloudMetadataGetProtocol(CloudMetadataPort port, CloudMetadataProtocol *out) {
    if (!out || port < CloudMetadataFields || port > CloudMetadataAuth)
        return BadInput;
    constexpr auto ports = std::array{client::Connect, client::ConnectSettings, client::ConnectAuth};
    LocalSession local;
    const Result open = ports[port](local.session);
    if (R_FAILED(open))
        return open;
    Protocol reply{};
    const Result rc = client::GetProtocol(local.session, reply);
    if (R_SUCCEEDED(rc))
        *out = {reply.major, reply.minor, reply.capabilities};
    return rc;
}
