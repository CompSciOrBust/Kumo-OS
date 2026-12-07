#include <cloud_metadata/client.hpp>

namespace cloud_metadata::client {

Result Connect(Service &s) {
    return smGetService(&s, "cld:meta");
}

Result ConnectAuth(Service &s) {
    return smGetService(&s, AuthServiceName);
}

Result ConnectSettings(Service &s) {
    return smGetService(&s, SettingsServiceName);
}

Result GetSetting(Service &s, std::string_view key, void *buffer, size_t n, Output &out) {
    return serviceDispatchOut(&s, 1, out,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{key.data(), key.size()}, {buffer, n}});
}

Result GetProtocol(Service &s, Protocol &out) {
    return serviceDispatchOut(&s, 0, out);
}

Result GetProvider(Service &s, ProviderReply &out) {
    return serviceDispatchOut(&s, 3, out);
}

Result GetField(Service &s, Field f, void *buffer, size_t n, Output &out) {
    FieldRequest in{u32(f), 0};
    return serviceDispatchInOut(&s, 1, in, out,
                                .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                .buffers = {{buffer, n}});
}

Result GetGcpAccessToken(Service &s, void *buffer, size_t n, Output &out) {
    TokenRequest in{};
    return serviceDispatchInOut(&s, 2, in, out,
                                .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                .buffers = {{buffer, n}});
}

Result GetAwsCredentials(Service &s, void *buffer, size_t n, Output &out) {
    TokenRequest in{};
    return serviceDispatchInOut(&s, 4, in, out,
                                .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                .buffers = {{buffer, n}});
}
} // namespace cloud_metadata::client
