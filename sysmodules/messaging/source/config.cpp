#include "config.hpp"
#include <kumo/cloud/config_settings.hpp>

#include <rapidjson/document.h>

#include <algorithm>
#include <initializer_list>
#include <set>
#include <utility>

namespace messaging {
namespace {

using namespace kumo::cloud;

constexpr std::size_t MaxAliases = 64;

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
    return kumo::cloud::ValidAlias(path);
}

bool VisibleAscii(std::string_view value, std::size_t limit) {
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](char ch) { return ch >= '!' && ch <= '~'; });
}

bool ParsePublisher(const Value &value, const CredentialMap &credentials, PublisherConfig &out) {
    if (!HasFields(value, {"provider", "topic"}, {"credential"}))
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
        return ResolveCredential(value, credentials, Cloud::Aws, out.credential, true);
    }
    if (provider != "gcp" || !ValidResource(topic, "topics/"))
        return false;
    out.provider = Provider::Gcp;
    out.topic = topic;
    return ResolveCredential(value, credentials, Cloud::Gcp, out.credential, true);
}

bool ParseSubscription(const Value &value, const CredentialMap &credentials, SubscriptionConfig &out) {
    if (!HasFields(value, {"provider", "mode", "subscription"}, {"push", "credential"}))
        return false;

    const auto resource = AsString(value["subscription"]);
    const auto provider = AsString(value["provider"]);
    const auto mode = AsString(value["mode"]);
    const bool aws = provider == "aws";
    std::string host, region;
    out.subscription = resource;
    if (mode == "pull" && !value.HasMember("push")) {
        if (!(aws ? ParseSqsQueue(resource, host, region)
                  : provider == "gcp" && ValidResource(resource, "subscriptions/")))
            return false;
        out.provider = aws ? Provider::Aws : Provider::Gcp;
        out.mode = DeliveryMode::Pull;
        return ResolveCredential(value, credentials, aws ? Cloud::Aws : Cloud::Gcp, out.credential, true);
    }
    if (mode != "push" || !value.HasMember("push"))
        return false;

    const auto &push = value["push"];
    if (aws) {
        if (!HasFields(push, {"path"}) || !ParseSnsTopic(resource, host, region) ||
            !ResolveCredential(value, credentials, Cloud::Aws, out.credential, true))
            return false;
        out.provider = Provider::AwsSns;
    } else {
        if (provider != "gcp" || value.HasMember("credential") ||
            !ValidResource(resource, "subscriptions/") ||
            !HasFields(push, {"path", "audience", "service_account_email"}))
            return false;
        const auto audience = AsString(push["audience"]);
        const auto email = AsString(push["service_account_email"]);
        if (!VisibleAscii(audience, 512) || !VisibleAscii(email, 254) || email.find('@') == email.npos)
            return false;
        out.provider = Provider::Gcp;
        out.push.audience = audience;
        out.push.service_account_email = email;
    }
    const auto path = AsString(push["path"]);
    if (!ValidPushPath(path))
        return false;
    out.mode = DeliveryMode::Push;
    out.push.path = path;
    return true;
}

template <typename Entry>
bool ParseAliases(const Value &value, const CredentialMap &credentials, std::vector<Entry> &entries,
                  bool (*parse)(const Value &, const CredentialMap &, Entry &), std::string *invalid_alias) {
    if (!value.IsObject() || value.MemberCount() > MaxAliases)
        return false;

    std::set<std::string_view> aliases;
    entries.reserve(value.MemberCount());
    for (const auto &member : value.GetObject()) {
        const auto alias = AsString(member.name);
        if (!kumo::cloud::ValidAlias(alias) || !aliases.insert(alias).second)
            return false;
        Entry entry{};
        if (!parse(member.value, credentials, entry)) {
            if (invalid_alias)
                *invalid_alias = alias;
            return false;
        }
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
    return kumo::cloud::ValidAlias(alias);
}

bool ParseConfig(std::string_view json, Config &out, std::string *invalid_alias,
                 kumo::cloud::ConfigSettings *settings) {
    if (invalid_alias)
        invalid_alias->clear();
    if (json.empty() || json.size() > MaxConfigBytes || json.contains('\0'))
        return false;

    rapidjson::Document document;
    document.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    return !document.HasParseError() && (!settings || settings->Resolve(document)) &&
           ParseConfigDocument(document, out, invalid_alias);
}

bool ParseConfigDocument(const rapidjson::Document &document, Config &out, std::string *invalid_alias) {
    if (invalid_alias)
        invalid_alias->clear();
    if (!HasFields(document, {"version"}, {"push_enabled", "publishers", "subscriptions", "credentials"}) ||
        !document["version"].IsUint() || document["version"].GetUint() != 1)
        return false;

    Config parsed;
    CredentialMap credentials;
    if (!ParseCredentialMap(document, credentials))
        return false;
    if (document.HasMember("push_enabled")) {
        if (!document["push_enabled"].IsBool())
            return false;
        parsed.push_enabled = document["push_enabled"].GetBool();
    }
    if (document.HasMember("publishers") &&
        !ParseAliases(document["publishers"], credentials, parsed.publishers, ParsePublisher, invalid_alias))
        return false;
    if (document.HasMember("subscriptions") &&
        !ParseAliases(document["subscriptions"], credentials, parsed.subscriptions, ParseSubscription,
                      invalid_alias))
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
