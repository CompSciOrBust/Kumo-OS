#pragma once

#include <rapidjson/document.h>
#include <algorithm>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace kumo::cloud {

using rapidjson::Value;

inline std::string_view AsString(const Value &value) {
    return value.IsString() ? std::string_view(value.GetString(), value.GetStringLength())
                            : std::string_view{};
}

inline bool HasFields(const Value &object, std::initializer_list<std::string_view> required,
                      std::initializer_list<std::string_view> optional = {}) {
    if (!object.IsObject() || object.MemberCount() < required.size() ||
        object.MemberCount() > required.size() + optional.size())
        return false;
    std::set<std::string_view> seen;
    for (const auto &member : object.GetObject()) {
        const auto name = AsString(member.name);
        if ((std::find(required.begin(), required.end(), name) == required.end() &&
             std::find(optional.begin(), optional.end(), name) == optional.end()) ||
            !seen.insert(name).second)
            return false;
    }
    for (const auto field : required)
        if (!seen.count(field))
            return false;
    return true;
}

inline bool AsciiLowerOrDigit(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

inline bool ValidAlias(std::string_view alias) {
    if (alias.empty() || alias.size() > 64 || !AsciiLowerOrDigit(alias.front()))
        return false;
    for (char ch : alias)
        if (!AsciiLowerOrDigit(ch) && ch != '-' && ch != '_')
            return false;
    return true;
}

enum class Cloud { Aws, Gcp };
enum class CredentialType { Ec2Instance, GceInstance, AwsCredentialsFile, GcpServiceAccountFile, AwsSecretRef, GcpSecretRef };

struct CredentialConfig {
    CredentialType type = CredentialType::Ec2Instance;
    std::string path, profile, alias;

    bool operator==(const CredentialConfig &other) const {
        return type == other.type && path == other.path && profile == other.profile && alias == other.alias;
    }
};

using CredentialMap = std::map<std::string_view, CredentialConfig>;

inline bool ValidCredentialPath(std::string_view path) {
    constexpr std::string_view prefix = "system:/credentials/";
    if (path.size() <= prefix.size() || path.size() > 128 || path.substr(0, prefix.size()) != prefix)
        return false;
    path.remove_prefix(prefix.size());
    if (path == "." || path == "..")
        return false;
    for (char ch : path)
        if (!AsciiLowerOrDigit(ch) && !(ch >= 'A' && ch <= 'Z') && ch != '.' && ch != '-' && ch != '_')
            return false;
    return true;
}

inline bool ValidProfile(std::string_view profile) {
    if (profile.empty() || profile.size() > 128)
        return false;
    for (char ch : profile)
        if (ch < '!' || ch > '~' || ch == '[' || ch == ']')
            return false;
    return true;
}

inline bool ParseCredential(const Value &object, CredentialConfig &out) {
    if (!object.IsObject() || !object.HasMember("type"))
        return false;
    const auto type = AsString(object["type"]);
    CredentialConfig parsed;
    if (type == "ec2_instance" || type == "gce_instance") {
        if (!HasFields(object, {"type"}))
            return false;
        parsed.type = type == "ec2_instance" ? CredentialType::Ec2Instance : CredentialType::GceInstance;
    } else if (type == "secret_ref") {
        if (!HasFields(object, {"type", "alias"}, {"profile"}) || !ValidAlias(AsString(object["alias"])))
            return false;
        parsed.type = CredentialType::AwsSecretRef;
        parsed.alias = AsString(object["alias"]);
        if (object.HasMember("profile")) {
            const auto profile = AsString(object["profile"]);
            if (!ValidProfile(profile))
                return false;
            parsed.profile = profile;
        }
    } else if (type == "gcp_service_account_file" || type == "aws_credentials_file") {
        const bool aws = type == "aws_credentials_file";
        if (!(aws ? HasFields(object, {"type", "path"}, {"profile"}) : HasFields(object, {"type", "path"})))
            return false;
        const auto path = AsString(object["path"]);
        if (!ValidCredentialPath(path))
            return false;
        parsed.type = aws ? CredentialType::AwsCredentialsFile : CredentialType::GcpServiceAccountFile;
        parsed.path = path;
        if (aws) {
            const auto profile = object.HasMember("profile") ? AsString(object["profile"]) : "default";
            if (!ValidProfile(profile))
                return false;
            parsed.profile = profile;
        }
    } else {
        return false;
    }
    out = std::move(parsed);
    return true;
}

inline bool ParseCredentialMap(const Value &document, CredentialMap &out) {
    if (!document.HasMember("credentials"))
        return true;
    const auto &map = document["credentials"];
    if (!map.IsObject() || map.MemberCount() > 128)
        return false;
    for (const auto &member : map.GetObject()) {
        const auto name = AsString(member.name);
        CredentialConfig credential;
        if (!ValidAlias(name) || !ParseCredential(member.value, credential) ||
            !out.emplace(name, std::move(credential)).second)
            return false;
    }
    return true;
}

inline bool ResolveCredential(const Value &resource, const CredentialMap &map, Cloud cloud,
                              CredentialConfig &out, bool allow_secret_ref = false) {
    if (!resource.HasMember("credential")) {
        out.type = cloud == Cloud::Aws ? CredentialType::Ec2Instance : CredentialType::GceInstance;
        return true;
    }
    const auto &selector = resource["credential"];
    if (selector.IsString()) {
        const auto found = map.find(AsString(selector));
        if (found == map.end())
            return false;
        out = found->second;
    } else if (!ParseCredential(selector, out)) {
        return false;
    }
    if (out.type == CredentialType::AwsSecretRef) {
        if (!allow_secret_ref)
            return false;
        if (cloud == Cloud::Gcp) {
            if (!out.profile.empty())
                return false;
            out.type = CredentialType::GcpSecretRef;
        } else if (out.profile.empty()) {
            out.profile = "default";
        }
        return true;
    }
    const bool aws =
        out.type == CredentialType::Ec2Instance || out.type == CredentialType::AwsCredentialsFile;
    return aws == (cloud == Cloud::Aws);
}

} // namespace kumo::cloud
