#pragma once
#include "provider.hpp"

namespace messaging {
PublishResult PublishSqs(std::string_view queue, std::string_view payload, std::string_view attributes);
Status PullSqs(std::string_view queue, Delivery &out);
Status SettleSqs(std::string_view queue, std::string_view receipt, Settlement settlement);

} // namespace messaging
