#include "sns_message.hpp"
#include "aws_request.hpp"
#include <algorithm>
#include <ctime>

namespace messaging {
using namespace detail;

namespace {
bool Timestamp(std::string_view text, std::uint64_t &seconds) {
    if ((text.size() != 20 && text.size() != 24) || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text.back() != 'Z')
        return false;
    if (text.size() == 24 && (text[19] != '.' || !std::ranges::all_of(text.substr(20, 3), [](char c) {
                                  return c >= '0' && c <= '9';
                              })))
        return false;
    const auto number = [&](std::size_t offset, std::size_t count) {
        int value = 0;
        for (char c : text.substr(offset, count)) {
            if (c < '0' || c > '9')
                return -1;
            value = value * 10 + c - '0';
        }
        return value;
    };
    const int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    const int hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
    if (year < 2020 || year > 2200 || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 ||
        hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59)
        return false;
    // Gregorian days since Unix epoch, independent of local timezone/libc timegm support.
    const int y = year - (month <= 2);
    const int era = y / 400;
    const unsigned yoe = y - era * 400;
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const auto days = era * 146097 + static_cast<int>(doe) - 719468;
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    constexpr int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (day > lengths[month - 1] + (month == 2 && leap))
        return false;
    seconds = static_cast<std::uint64_t>(days) * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}
} // namespace

bool ParseSnsMessage(std::string_view body, std::string_view topic, std::uint64_t now, SnsMessage &out) {
    if (body.empty() || body.size() > 64 * 1024 || body.contains('\0') || now < 1577836800 || now > INT64_MAX)
        return false;
    rapidjson::Document json;
    json.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data(),
                                                                                       body.size());
    if (json.HasParseError() || !json.IsObject() || !HasUniqueFields(json) ||
        Field(json, "TopicArn") != topic)
        return false;
    std::string host, region;
    if (!ParseSnsTopic(topic, host, region))
        return false;
    SnsMessage message{};
    message.topic = topic;
    message.id = Field(json, "MessageId");
    const auto type = Field(json, "Type");
    if (type == "Notification")
        message.type = SnsType::Notification;
    else if (type == "SubscriptionConfirmation")
        message.type = SnsType::SubscriptionConfirmation;
    else if (type == "UnsubscribeConfirmation")
        message.type = SnsType::UnsubscribeConfirmation;
    else
        return false;
    if (message.id.size() != 36)
        return false;
    for (std::size_t i = 0; i < message.id.size(); ++i) {
        const char c = message.id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-')
                return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    const auto version = Field(json, "SignatureVersion");
    if (version != "1" && version != "2")
        return false;
    message.signature_version = version == "1" ? 1 : 2;
    std::uint64_t stamp;
    if (!Timestamp(Field(json, "Timestamp"), stamp) || stamp > now + 60 || stamp + 2 * 86400 < now)
        return false;
    const auto url = Field(json, "SigningCertURL");
    const auto prefix = "https://" + host + "/SimpleNotificationService-";
    if (!url.starts_with(prefix) || !url.ends_with(".pem"))
        return false;
    const auto id = url.substr(prefix.size(), url.size() - prefix.size() - 4);
    if ((id.size() != 32 && id.size() != 64) || !std::ranges::all_of(id, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        }))
        return false;
    message.certificate_url = url;
    const auto signature = Field(json, "Signature");
    if (signature.empty() || signature.size() > 1024 || !DecodeBase64(signature, message.signature) ||
        message.signature.size() < 256 || message.signature.size() > 512)
        return false;
    const auto append = [&](const char *field) {
        const auto it = json.FindMember(field);
        if (it == json.MemberEnd() || !it->value.IsString())
            return false;
        const auto value = Field(json, field);
        if (value.contains('\0'))
            return false;
        message.canonical += std::string(field) + "\n" + std::string(value) + "\n";
        return true;
    };
    if (!append("Message") || !append("MessageId"))
        return false;
    if (message.type == SnsType::Notification) {
        if (json.HasMember("Subject") && !append("Subject"))
            return false;
    } else {
        if (!append("SubscribeURL"))
            return false;
        message.token = Field(json, "Token");
        if (message.token.empty() || message.token.size() > 8192 ||
            !std::ranges::all_of(message.token, [](char c) { return c >= '!' && c <= '~'; }))
            return false;
    }
    if (!append("Timestamp"))
        return false;
    if (message.type != SnsType::Notification && !append("Token"))
        return false;
    if (!append("TopicArn") || !append("Type"))
        return false;
    if (message.type == SnsType::Notification) {
        message.delivery.message_id = message.id;
        if (!ReadAwsMessage(Field(json, "Message"), message.delivery))
            return false;
        // Native SNS MessageAttributes are not covered by its signature. Only attributes
        // inside our signed Message envelope are exposed to consumers.
    }
    out = std::move(message);
    return true;
}
} // namespace messaging
