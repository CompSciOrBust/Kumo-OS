#include "config.hpp"
#include <kumo/cloud/config_settings.hpp>
#include <bucket/protocol.hpp>
#include <cstring>

namespace bucket {
namespace {

bool ValidS3Part(std::string_view value) {
    for (char ch : value)
        if (!kumo::cloud::AsciiLowerOrDigit(ch) && ch != '-')
            return false;
    return true;
}

bool ValidSigningAccount(std::string_view value) {
    constexpr std::string_view suffix = ".gserviceaccount.com";
    const auto at = value.find('@');
    if (value.size() > 320 || at == 0 || at == value.npos || at + 1 + suffix.size() >= value.size() ||
        value.substr(value.size() - suffix.size()) != suffix)
        return false;
    for (const char ch : value)
        if (!kumo::cloud::AsciiLowerOrDigit(ch) && ch != '-' && ch != '.' && ch != '@')
            return false;
    return value.find('@', at + 1) == value.npos;
}

} // namespace

bool ParseConfig(const char *json, std::size_t size, Config &out, const char *&error,
                 std::string *invalid_alias, kumo::cloud::ConfigSettings *settings) {
    error = "invalid configuration";
    if (invalid_alias)
        invalid_alias->clear();
    if (!json || !size || size > MaxConfigBytes || std::memchr(json, 0, size))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json, size);
    if (doc.HasParseError() || (settings && !settings->Resolve(doc)) ||
        !ParseConfigDocument(doc, out, invalid_alias))
        return false;
    error = nullptr;
    return true;
}

bool ParseConfigDocument(const rapidjson::Document &doc, Config &out, std::string *invalid_alias) {
    using namespace kumo::cloud;
    if (invalid_alias)
        invalid_alias->clear();
    if (!HasFields(doc, {"version", "buckets"}, {"credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 || !doc["buckets"].IsObject() ||
        doc["buckets"].MemberCount() > 32)
        return false;

    CredentialMap credentials;
    if (!ParseCredentialMap(doc, credentials))
        return false;
    Config candidate;
    std::set<std::string_view> aliases;
    for (const auto &member : doc["buckets"].GetObject()) {
        const auto alias = AsString(member.name);
        const auto &entry = member.value;
        if (!ValidAlias(alias) || !aliases.insert(alias).second)
            return false;
        if (invalid_alias)
            *invalid_alias = alias;
        if (!entry.IsObject() || !entry.HasMember("provider"))
            return false;
        const auto provider = AsString(entry["provider"]);
        const bool aws = provider == "aws";
        if (!(aws ? HasFields(entry, {"provider", "bucket", "region"}, {"credential"})
                  : provider == "gcp" && HasFields(entry, {"provider", "bucket"}, {"credential", "signing_service_account"})))
            return false;
        const auto name = AsString(entry["bucket"]);
        if (name.empty() || name.size() > 222 || !ValidUtf8(name.data(), name.size()))
            return false;

        BucketConfig bucket;
        bucket.name = alias;
        bucket.provider_bucket = name;
        if (aws) {
            const auto region = AsString(entry["region"]);
            if (region.empty() || region.size() > 64 || !ValidS3Part(region) || name.size() < 3 ||
                name.size() > 63 || !ValidS3Part(name))
                return false;
            bucket.region = region;
        }
        if (!ResolveCredential(entry, credentials, aws ? Cloud::Aws : Cloud::Gcp, bucket.credential, true))
            return false;
        if (entry.HasMember("signing_service_account")) {
            const auto signer = AsString(entry["signing_service_account"]);
            if (bucket.credential.type != CredentialType::GceInstance || !ValidSigningAccount(signer))
                return false;
            bucket.signing_service_account = signer;
        }
        candidate.buckets.push_back(std::move(bucket));
    }

    out = std::move(candidate);
    if (invalid_alias)
        invalid_alias->clear();
    return true;
}
} // namespace bucket
