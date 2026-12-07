#pragma once
#include "provider.hpp"
#include <cstdint>

namespace messaging {
enum class SnsType { Notification, SubscriptionConfirmation, UnsubscribeConfirmation };

struct SnsMessage {
    SnsType type;
    std::string topic, id, certificate_url, canonical, signature, token;
    unsigned signature_version;
    Delivery delivery;
};

// Parse only: no network or cryptography. Output changes only after complete validation.
bool ParseSnsMessage(std::string_view body, std::string_view topic, std::uint64_t now, SnsMessage &out);
bool VerifySnsSignature(const SnsMessage &message, std::string_view pem, std::uint64_t now);
} // namespace messaging
