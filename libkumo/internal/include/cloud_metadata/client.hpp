#pragma once

#include <cloud_metadata/protocol.hpp>
#include <switch.h>

namespace cloud_metadata::client {

Result Connect(Service &service);
Result ConnectAuth(Service &service);
Result ConnectSettings(Service &service);

Result GetProtocol(Service &service, Protocol &out);

Result GetProvider(Service &service, ProviderReply &out);

// Use a session returned by ConnectSettings. GetProtocol works on all three ports.
Result GetSetting(Service &service, std::string_view key, void *buffer, size_t size, Output &out);

Result GetField(Service &service, Field field, void *buffer, size_t size, Output &out);

// Use a session returned by ConnectAuth for credentials.
Result GetGcpAccessToken(Service &service, void *buffer, size_t size, Output &out);

Result GetAwsCredentials(Service &service, void *buffer, size_t size, Output &out);
} // namespace cloud_metadata::client
