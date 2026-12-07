#pragma once
#include "provider.hpp"

namespace messaging {
PublishResult PublishSns(std::string_view topic, std::string_view payload, std::string_view attributes);
Status ConfirmSnsSubscription(std::string_view topic, std::string_view token);
// SNS has no pull/receipt API; push settlement is owned by the gateway.
Status PullSns(std::string_view topic, Delivery &out);
Status SettleSns(std::string_view topic, std::string_view receipt, Settlement settlement);
} // namespace messaging
