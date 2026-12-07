#pragma once

#include "config.hpp"

#include <messaging/protocol.hpp>

namespace messaging {

struct PublishResult {
    Status status;
    std::string message_id;
};

struct Delivery {
    std::string ack_id;
    std::string message_id;
    std::string payload;
    std::string attributes;
};

enum class Settlement { Ack, Nack, Extend };

struct ProviderAdapter {
    PublishResult (*publish)(const RequestCredential *identity, std::string_view topic,
                             std::string_view payload, std::string_view attributes);
    Status (*pull)(const RequestCredential *identity, std::string_view subscription, Delivery &out);
    Status (*settle)(const RequestCredential *identity, std::string_view subscription,
                     std::string_view receipt, Settlement action);
};

const ProviderAdapter &GetAdapter(Provider provider);

} // namespace messaging
