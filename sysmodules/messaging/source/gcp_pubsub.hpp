#pragma once

#include "provider.hpp"

namespace messaging {

// The caller must initialize BSD sockets and libcurl before cloud operations.
PublishResult PublishGcp(const RequestCredential *identity, std::string_view topic, std::string_view payload,
                         std::string_view attributes_json);
Status PullGcp(const RequestCredential *identity, std::string_view subscription, Delivery &out);
Status SettleGcp(const RequestCredential *identity, std::string_view subscription, std::string_view receipt,
                 Settlement settlement);
bool ReadPushMessage(std::string_view body, std::string_view subscription, Delivery &out);
bool FetchGoogleKeys(std::string &json, std::string &cache_control, std::string &age);
bool ValidAttributes(std::string_view json);

} // namespace messaging
