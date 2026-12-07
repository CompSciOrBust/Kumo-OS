#pragma once
#include "provider.hpp"

namespace messaging {
PublishResult PublishSqs(const RequestCredential *identity, std::string_view queue, std::string_view payload,
                         std::string_view attributes);
Status PullSqs(const RequestCredential *identity, std::string_view queue, Delivery &out);
Status SettleSqs(const RequestCredential *identity, std::string_view queue, std::string_view receipt,
                 Settlement settlement);

} // namespace messaging
