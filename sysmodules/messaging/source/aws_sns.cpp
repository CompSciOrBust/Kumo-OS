#include "aws_sns.hpp"
#include "aws_request.hpp"
#include "gcp_pubsub.hpp"
#include <algorithm>

namespace messaging {
namespace {
std::string Encode(std::string_view value) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~')
            out += c;
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string_view Element(std::string_view xml, std::string_view name) {
    const auto open = "<" + std::string(name) + ">";
    const auto close = "</" + std::string(name) + ">";
    const auto start = xml.find(open);
    if (start == xml.npos || xml.find(open, start + open.size()) != xml.npos)
        return {};
    const auto end = xml.find(close, start + open.size());
    if (end == xml.npos)
        return {};
    auto value = xml.substr(start + open.size(), end - start - open.size());
    if (value.empty() || value.size() > 512 || value.find_first_of("<>&\r\n\t ") != value.npos ||
        value.contains('\0'))
        return {};
    return value;
}

Status ResponseStatus(const detail::HttpReply &reply) {
    if (reply.transport != Status::Ok)
        return reply.transport;
    if (reply.status == 200)
        return Status::Ok;
    if (reply.status == 401 || reply.status == 403)
        return Status::AccessDenied;
    if (reply.status == 404)
        return Status::NotFound;
    if (reply.status == 429)
        return Status::Unavailable;
    if (reply.status == 400) {
        const auto code = Element(reply.body, "Code");
        if (code == "AuthorizationError" || code == "InvalidSecurity" || code == "ExpiredToken" ||
            code == "InvalidClientTokenId" || code == "SignatureDoesNotMatch")
            return Status::AccessDenied;
        if (code == "Throttled" || code == "Throttling" || code == "KMSThrottling")
            return Status::Unavailable;
        return Status::InvalidArgument;
    }
    return Status::OutcomeUnknown;
}

detail::HttpReply Request(const RequestCredential *identity, std::string_view topic, const std::string &body,
                          long timeout = 2) {
    std::string host, region;
    if (!ParseSnsTopic(topic, host, region))
        return {};
    return RequestAws(identity, host, region, "sns", "application/x-www-form-urlencoded", "", body, timeout);
}
} // namespace

PublishResult PublishSns(const RequestCredential *identity, std::string_view topic, std::string_view payload,
                         std::string_view attributes) {
    std::string host, region;
    if (!ParseSnsTopic(topic, host, region) || payload.size() > MaxPayloadBytes ||
        !ValidAttributes(attributes) || (payload.empty() && attributes.empty()))
        return {Status::InvalidArgument, {}};
    const auto message = BuildAwsMessage(payload, attributes);
    // Match SQS's bounded receive envelope, including JSON escaping of this string.
    std::size_t encoded = 0;
    for (unsigned char c : message)
        encoded += c == '"' || c == '\\' ? 2 : c < 32 ? 6 : 1;
    if (encoded > 55 * 1024)
        return {Status::InvalidArgument, {}};
    const auto reply = Request(identity, topic,
                               "Action=Publish&Message=" + Encode(message) + "&TopicArn=" + Encode(topic) +
                                   "&Version=2010-03-31",
                               15);
    const auto status = ResponseStatus(reply);
    if (status != Status::Ok)
        return {status, {}};
    const auto id = Element(reply.body, "MessageId");
    if (id.empty() || id.size() > MaxMessageIdBytes)
        return {Status::OutcomeUnknown, {}};
    return {Status::Ok, std::string(id)};
}

Status ConfirmSnsSubscription(const RequestCredential *identity, std::string_view topic,
                              std::string_view token) {
    if (token.empty() || token.size() > 8192 || token.contains('\0'))
        return Status::InvalidArgument;
    const auto reply =
        Request(identity, topic,
                "Action=ConfirmSubscription&AuthenticateOnUnsubscribe=true&Token=" + Encode(token) +
                    "&TopicArn=" + Encode(topic) + "&Version=2010-03-31");
    const auto status = ResponseStatus(reply);
    if (status != Status::Ok)
        return status;
    const auto arn = Element(reply.body, "SubscriptionArn");
    return arn.starts_with(std::string(topic) + ":") ? Status::Ok : Status::OutcomeUnknown;
}

Status PullSns(const RequestCredential *, std::string_view, Delivery &) {
    return Status::InvalidArgument;
}

Status SettleSns(const RequestCredential *, std::string_view, std::string_view, Settlement) {
    return Status::InvalidArgument;
}
} // namespace messaging
