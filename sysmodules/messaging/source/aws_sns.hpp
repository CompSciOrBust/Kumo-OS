#pragma once
#include "provider.hpp"

namespace messaging {
PublishResult PublishSns(const RequestCredential *identity, std::string_view topic, std::string_view payload,
                         std::string_view attributes);
Status ConfirmSnsSubscription(const RequestCredential *identity, std::string_view topic,
                              std::string_view token);
// SNS has no pull/receipt API; push settlement is owned by the gateway.
Status PullSns(const RequestCredential *identity, std::string_view topic, Delivery &out);
Status SettleSns(const RequestCredential *identity, std::string_view topic, std::string_view receipt,
                 Settlement settlement);
} // namespace messaging
