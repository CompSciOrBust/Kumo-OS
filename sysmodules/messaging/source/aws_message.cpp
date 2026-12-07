#include "aws_request.hpp"
#include "gcp_pubsub.hpp"
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace messaging {
using namespace detail;

std::string BuildAwsMessage(std::string_view payload, std::string_view attributes) {
    using JsonWriter = rapidjson::Writer<rapidjson::StringBuffer>;
    // An explicit versioned envelope preserves the binary SDK contract over SQS's text body.
    rapidjson::StringBuffer envelope;
    JsonWriter message(envelope);
    message.StartObject();
    message.Key("kumo_messaging");
    message.Uint(1);
    const auto data = Base64(payload);
    message.Key("data");
    message.String(data.data(), data.size());
    if (!attributes.empty()) {
        message.Key("attributes");
        message.RawValue(attributes.data(), attributes.size(), rapidjson::kObjectType);
    }
    message.EndObject();
    return {envelope.GetString(), envelope.GetSize()};
}

bool ReadAwsMessage(std::string_view body, Delivery &delivery) {
    if (body.empty() || body.size() > 64 * 1024)
        return false;
    rapidjson::Document envelope;
    envelope.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data(),
                                                                                           body.size());
    if (!envelope.HasParseError() && envelope.IsObject() && envelope.HasMember("kumo_messaging")) {
        if (!HasUniqueFields(envelope) || !envelope["kumo_messaging"].IsUint() ||
            envelope["kumo_messaging"].GetUint() != 1 || envelope.HasMember("messageId"))
            return false;
        rapidjson::Value id;
        id.SetString(delivery.message_id.data(), delivery.message_id.size(), envelope.GetAllocator());
        envelope.AddMember("messageId", id, envelope.GetAllocator());
        if (!ReadMessage(envelope, delivery))
            return false;
    } else {
        // External producers may send ordinary UTF-8 SQS bodies without the SDK envelope.
        if (body.empty() || body.size() > MaxPayloadBytes)
            return false;
        delivery.payload = body;
    }
    return true;
}
} // namespace messaging
