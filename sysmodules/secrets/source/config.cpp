#include "config.hpp"
#include <kumo/cloud/config_settings.hpp>

#include <charconv>

namespace secrets {
namespace {
using namespace kumo::cloud;

bool Digit(char ch) { return ch >= '0' && ch <= '9'; }

bool Letter(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool Alnum(char ch) { return Letter(ch) || Digit(ch); }

bool ValidPart(std::string_view part, std::size_t limit, std::string_view punctuation) {
    return !part.empty() && part.size() <= limit && std::ranges::all_of(part, [&](char ch) {
        return Alnum(ch) || punctuation.contains(ch);
    });
}

bool ValidAws(const Resource &resource) {
    const auto region = std::string_view(resource.region);
    if (region.empty() || region.size() > 32 || region.starts_with("cn-") ||
        region.starts_with("us-gov-") || region.starts_with("us-iso") ||
        !Letter(region.front()) || !region.contains('-') || region.contains("--") ||
        !Digit(region.back()) ||
        !std::ranges::all_of(region, [](char ch) { return AsciiLowerOrDigit(ch) || ch == '-'; }))
        return false;

    auto name = std::string_view(resource.secret);
    const bool arn = name.starts_with("arn:");
    if (arn) {
        const auto prefix = "arn:aws:secretsmanager:" + resource.region + ":";
        if (!name.starts_with(prefix))
            return false;
        name.remove_prefix(prefix.size());
        const auto account = name.substr(0, 12);
        if (account.size() != 12 ||
            !std::ranges::all_of(account, Digit))
            return false;
        name.remove_prefix(12);
        if (!name.starts_with(":secret:"))
            return false;
        name.remove_prefix(8);
        if (name.size() <= 7 || name[name.size() - 7] != '-' ||
            !std::ranges::all_of(name.substr(name.size() - 6), Alnum))
            return false;
        name.remove_suffix(7);
    }
    return ValidPart(name, 512, "/_+=.@-");
}

bool ValidGcp(std::string_view name) {
    if (!name.starts_with("projects/"))
        return false;
    name.remove_prefix(9);
    const auto slash = name.find('/');
    if (slash == name.npos || !ValidPart(name.substr(0, slash), 128, "-"))
        return false;
    name.remove_prefix(slash);
    if (!name.starts_with("/secrets/"))
        return false;
    name.remove_prefix(9);
    return ValidPart(name, 255, "-_");
}

bool ValidGcpVersion(std::string_view version) {
    if (!ValidPart(version, 63, "-_"))
        return false;
    if (Letter(version.front()))
        return true;
    return version.front() != '0' && std::ranges::all_of(version, Digit);
}

bool ParseAllowedPrograms(const Value &resource, std::vector<std::uint64_t> &out) {
    if (!resource.HasMember("allowed_program_ids"))
        return true;
    const auto &ids = resource["allowed_program_ids"];
    if (!ids.IsArray() || ids.Empty() || ids.Size() > 32)
        return false;
    for (const auto &element : ids.GetArray()) {
        auto id = AsString(element);
        if (id.size() != 18 || !id.starts_with("0x"))
            return false;
        id.remove_prefix(2);
        std::uint64_t value = 0;
        const auto end = id.data() + id.size();
        const auto parsed = std::from_chars(id.data(), end, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0 ||
            std::ranges::find(out, value) != out.end())
            return false;
        out.push_back(value);
    }
    return true;
}

bool ParseResource(const Value &value, const CredentialMap &credentials, Resource &resource) {
    if (!value.IsObject() || !value.HasMember("provider"))
        return false;
    const auto provider = AsString(value["provider"]);
    if (provider == "aws") {
        if (!HasFields(value, {"provider", "secret", "region"}, {"credential", "version_id", "allowed_program_ids"}))
            return false;
        resource.cloud = Cloud::Aws;
        resource.secret = AsString(value["secret"]);
        resource.region = AsString(value["region"]);
        if (value.HasMember("version_id")) {
            resource.version = AsString(value["version_id"]);
            if (resource.version.size() < 32 || !ValidPart(resource.version, 64, "-_"))
                return false;
        }
        if (!ValidAws(resource))
            return false;
    } else if (provider == "gcp") {
        if (!HasFields(value, {"provider", "secret"}, {"credential", "version", "allowed_program_ids"}))
            return false;
        resource.cloud = Cloud::Gcp;
        resource.secret = AsString(value["secret"]);
        resource.version = value.HasMember("version") ? AsString(value["version"]) : "latest";
        if (!ValidGcp(resource.secret) || !ValidGcpVersion(resource.version))
            return false;
    } else {
        return false;
    }
    return ParseAllowedPrograms(value, resource.allowed_program_ids) &&
           ResolveCredential(value, credentials, resource.cloud, resource.credential);
}
} // namespace

bool ParseConfig(std::string_view text, Config &out, std::string &invalid_alias,
                 kumo::cloud::ConfigSettings *settings) {
    invalid_alias.clear();
    if (text.empty() || text.size() > MaxConfigBytes || text.contains('\0'))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(text.data(), text.size());
    if (doc.HasParseError() || (settings && !settings->Resolve(doc)) ||
        !HasFields(doc, {"version", "secrets"}, {"credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1)
        return false;

    CredentialMap credentials;
    const auto &resources = doc["secrets"];
    if (!ParseCredentialMap(doc, credentials) || !resources.IsObject() || resources.MemberCount() > 128)
        return false;
    Config parsed;
    for (const auto &member : resources.GetObject()) {
        const auto alias = AsString(member.name);
        if (!ValidAlias(alias))
            return false;
        invalid_alias = alias;
        Resource resource{};
        if (!ParseResource(member.value, credentials, resource) ||
            !parsed.emplace(alias, std::move(resource)).second)
            return false;
    }
    invalid_alias.clear();
    out = std::move(parsed);
    return true;
}

} // namespace secrets
