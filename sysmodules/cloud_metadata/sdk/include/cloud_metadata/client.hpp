#pragma once

#include <cloud_metadata/protocol.hpp>
#include <switch.h>

namespace cloud_metadata::client {

Result Connect(Service &service);

Result GetProtocol(Service &service, Protocol &out);

Result GetProvider(Service &service, ProviderReply &out);

Result GetField(Service &service, Field field, void *buffer, size_t size, Output &out);

Result GetGcpAccessToken(Service &service, void *buffer, size_t size, Output &out);

Result GetAwsCredentials(Service &service, void *buffer, size_t size, Output &out);
} // namespace cloud_metadata::client
