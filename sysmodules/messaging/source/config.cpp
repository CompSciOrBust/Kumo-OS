#include "config.hpp"
#include "../../bucket/source/s3_credentials.hpp"

#include <rapidjson/document.h>

#include <algorithm>
#include <initializer_list>
#include <set>
#include <utility>

namespace messaging {
namespace {

using rapidjson::Value;

constexpr std::size_t MaxAliases = 64;

std::string_view AsString(const Value &value) {
    if (!value.IsString())
        return {};
    return {value.GetString(), value.GetStringLength()};
}

bool HasFields(const Value &object, std::initializer_list<std::string_view> required,
               std::initializer_list<std::string_view> optional = {}) {
    if (!object.IsObject() || object.MemberCount() < required.size() ||
        object.MemberCount() > required.size() + optional.size())
        return false;

    std::set<std::string_view> seen;
    for (const auto &member : object.GetObject()) {
        const auto key = AsString(member.name);
        if (std::ranges::find(required, key) == required.end() &&
            std::ranges::find(optional, key) == optional.end())
            return false;
        if (!seen.insert(key).second)
            return false;
    }
    return std::ranges::all_of(required, [&](auto key) { return seen.contains(key); });
}

bool AsciiLowerOrDigit(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

bool ValidResource(std::string_view resource, std::string_view type) {
    if (!resource.starts_with("projects/"))
        return false;
    resource.remove_prefix(sizeof("projects/") - 1);
    const auto slash = resource.find('/');
    if (slash == resource.npos || slash == 0 || slash > 63)
        return false;
    const auto project = resource.substr(0, slash);
    if (!std::ranges::all_of(project, [](char ch) { return AsciiLowerOrDigit(ch) || ch == '-'; }))
        return false;

    resource.remove_prefix(slash + 1);
    if (!resource.starts_with(type))
        return false;
    resource.remove_prefix(type.size());
    if (resource.size() < 3 || resource.size() > 255 || resource.starts_with("goog"))
        return false;
    const auto is_letter = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    };
    return is_letter(resource.front()) && std::ranges::all_of(resource, [&](char ch) {
        return is_letter(ch) || AsciiLowerOrDigit(ch) || std::string_view{"-_.~+%"}.contains(ch);
    });
}

bool ValidPushPath(std::string_view path) {
    constexpr std::string_view prefix = "/api/v1/messaging/";
    if (!path.starts_with(prefix) || path.size() > 127)
        return false;
    path.remove_prefix(prefix.size());
    return ValidAlias(path);
}

bool VisibleAscii(std::string_view value, std::size_t limit) {
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](char ch) { return ch >= '!' && ch <= '~'; });
}

bool ParsePublisher(const Value &value, PublisherConfig &out) {
    if (!HasFields(value, {"provider", "topic"}))
        return false;
    auto topic = AsString(value["topic"]);
    const auto provider = AsString(value["provider"]);
    std::string host, region;
    if (provider == "aws") {
        if (ParseSnsTopic(topic, host, region))
            out.provider = Provider::AwsSns;
        else if (ParseSqsQueue(topic, host, region))
            out.provider = Provider::Aws;
        else
            return false;
        out.topic = topic;
        return true;
    }
    if (provider != "gcp" || !ValidResource(topic, "topics/"))
        return false;
    out.provider = Provider::Gcp;
    out.topic = topic;
    return true;
}

bool ParseSubscription(const Value &value, SubscriptionConfig &out) {
    if (!HasFields(value, {"provider", "mode", "subscription"},
                   {"path", "audience", "service_account_email"}))
        return false;

    const auto resource = AsString(value["subscription"]);
    const auto provider = AsString(value["provider"]);
    std::string host, region;
    if (provider == "aws") {
        if (AsString(value["mode"]) == "push") {
            if (value.MemberCount() != 4 || !value.HasMember("path") ||
                !ValidPushPath(AsString(value["path"])) || !ParseSnsTopic(resource, host, region))
                return false;
            out.provider = Provider::AwsSns;
            out.mode = DeliveryMode::Push;
            out.push.path = AsString(value["path"]);
        } else {
            if (value.MemberCount() != 3 || AsString(value["mode"]) != "pull" ||
                !ParseSqsQueue(resource, host, region))
                return false;
            out.provider = Provider::Aws;
            out.mode = DeliveryMode::Pull;
        }
        out.subscription = resource;
        return true;
    }
    if (provider != "gcp" || !ValidResource(resource, "subscriptions/"))
        return false;
    out.provider = Provider::Gcp;
    out.subscription = resource;

    const auto mode = AsString(value["mode"]);
    if (mode == "pull") {
        out.mode = DeliveryMode::Pull;
        return value.MemberCount() == 3;
    }
    if (mode != "push" || value.MemberCount() != 6)
        return false;

    const auto path = AsString(value["path"]);
    const auto audience = AsString(value["audience"]);
    const auto email = AsString(value["service_account_email"]);
    if (!ValidPushPath(path) || !VisibleAscii(audience, 512) ||
        !VisibleAscii(email, 254) || email.find('@') == email.npos)
        return false;
    out.mode = DeliveryMode::Push;
    out.push = {std::string(path), std::string(audience), std::string(email)};
    return true;
}

template <typename Entry>
bool ParseAliases(const Value &value, std::vector<Entry> &entries, bool (*parse)(const Value &, Entry &)) {
    if (!value.IsObject() || value.MemberCount() > MaxAliases)
        return false;

    std::set<std::string_view> aliases;
    entries.reserve(value.MemberCount());
    for (const auto &member : value.GetObject()) {
        const auto alias = AsString(member.name);
        if (!ValidAlias(alias) || !aliases.insert(alias).second)
            return false;
        Entry entry{};
        if (!parse(member.value, entry))
            return false;
        entry.alias = alias;
        entries.push_back(std::move(entry));
    }
    return true;
}

} // namespace

bool ParseSnsTopic(std::string_view arn, std::string &host, std::string &region) {
    const bool china = arn.starts_with("arn:aws-cn:sns:");
    const bool gov = arn.starts_with("arn:aws-us-gov:sns:");
    const std::string_view prefix = china ? "arn:aws-cn:sns:" : gov ? "arn:aws-us-gov:sns:" : "arn:aws:sns:";
    if (!arn.starts_with(prefix) || arn.size() > 512)
        return false;
    arn.remove_prefix(prefix.size());
    const auto colon = arn.find(':');
    if (colon == arn.npos)
        return false;
    const auto r = arn.substr(0, colon);
    if (r.size() < 5 || r.size() > 32 ||
        !std::ranges::all_of(r, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; }) ||
        china != r.starts_with("cn-") || gov != r.starts_with("us-gov-"))
        return false;
    arn.remove_prefix(colon + 1);
    if (arn.size() < 14 || arn[12] != ':' ||
        !std::ranges::all_of(arn.substr(0, 12), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    const auto topic = arn.substr(13);
    if (topic.empty() || topic.size() > 256 || !std::ranges::all_of(topic, [](char c) {
            return AsciiLowerOrDigit(c) || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        }))
        return false;
    region = r;
    host = "sns." + region + (china ? ".amazonaws.com.cn" : ".amazonaws.com");
    return true;
}

bool ParseSqsQueue(std::string_view url, std::string &host, std::string &region) {
    if (!url.starts_with("https://sqs.") || url.size() > 512)
        return false;
    url.remove_prefix(8);
    const auto slash = url.find('/');
    if (slash == url.npos)
        return false;
    const auto hostname = url.substr(0, slash);
    auto rest = hostname.substr(4);
    const auto dot = rest.find('.');
    if (dot == rest.npos)
        return false;
    const auto r = rest.substr(0, dot);
    if (r.size() < 5 || r.size() > 32 ||
        !std::ranges::all_of(r, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; }) ||
        rest.substr(dot) != (r.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com"))
        return false;
    rest = url.substr(slash + 1);
    if (rest.size() < 14 || rest[12] != '/' ||
        !std::ranges::all_of(rest.substr(0, 12), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    const auto queue = rest.substr(13);
    // FIFO needs group/deduplication semantics absent from the V1 client contract.
    if (queue.empty() || queue.size() > 80 || !std::ranges::all_of(queue, [](char c) {
            return AsciiLowerOrDigit(c) || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        }))
        return false;
    host = hostname;
    region = r;
    return true;
}

bool ValidAlias(std::string_view alias) {
    return !alias.empty() && alias.size() <= MaxAliasBytes && AsciiLowerOrDigit(alias.front()) &&
           std::ranges::all_of(alias, [](char ch) { return AsciiLowerOrDigit(ch) || ch == '-' || ch == '_'; });
}

bool ParseConfig(std::string_view json, Config &out) {
    if (json.empty() || json.size() > MaxConfigBytes || json.contains('\0'))
        return false;

    rapidjson::Document document;
    document.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    if (document.HasParseError() ||
        !HasFields(document, {"version"}, {"push_enabled", "publishers", "subscriptions", "aws"}) ||
        !document["version"].IsUint() || document["version"].GetUint() != 1)
        return false;

    Config parsed;
    if (document.HasMember("aws")) {
        const auto &aws = document["aws"];
        if (!aws.IsObject() || !aws.HasMember("type"))
            return false;
        const auto type = AsString(aws["type"]);
        if (type == "ec2_instance") {
            if (!HasFields(aws, {"type"}))
                return false;
        } else if (type == "aws_access_key") {
            if (!HasFields(aws, {"type", "access_key_id", "secret_access_key"}, {"session_token"}))
                return false;
            parsed.aws.type = type;
            parsed.aws.access_key_id = AsString(aws["access_key_id"]);
            parsed.aws.secret_access_key = AsString(aws["secret_access_key"]);
            if (aws.HasMember("session_token")) {
                parsed.aws.session_token = AsString(aws["session_token"]);
                if (parsed.aws.session_token.empty())
                    return false;
            }
            if (!bucket::s3::ValidCredentials(
                    {parsed.aws.access_key_id, parsed.aws.secret_access_key, parsed.aws.session_token}))
                return false;
        } else
            return false;
    }
    if (document.HasMember("push_enabled")) {
        if (!document["push_enabled"].IsBool())
            return false;
        parsed.push_enabled = document["push_enabled"].GetBool();
    }
    if (document.HasMember("publishers") &&
        !ParseAliases(document["publishers"], parsed.publishers, ParsePublisher))
        return false;
    if (document.HasMember("subscriptions") &&
        !ParseAliases(document["subscriptions"], parsed.subscriptions, ParseSubscription))
        return false;
    if (parsed.publishers.empty() && parsed.subscriptions.empty())
        return false;

    std::set<std::string_view> subscriptions;
    std::set<std::string_view> paths;
    for (const auto &entry : parsed.subscriptions) {
        if (entry.provider != Provider::AwsSns && !subscriptions.insert(entry.subscription).second)
            return false;
        if (entry.mode == DeliveryMode::Push && !paths.insert(entry.push.path).second)
            return false;
    }

    out = std::move(parsed);
    return true;
}

} // namespace messaging
