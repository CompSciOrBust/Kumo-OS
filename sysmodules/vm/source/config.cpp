#include "config.hpp"

#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <vm/protocol.hpp>

namespace kumo::vm {
namespace {

using namespace cloud;

bool Name(std::string_view value, size_t max) {
    return !value.empty() && value.size() <= max && AsciiLowerOrDigit(value.front()) &&
           AsciiLowerOrDigit(value.back()) && std::ranges::all_of(value, [](char ch) {
               return AsciiLowerOrDigit(ch) || ch == '-';
           });
}

bool ParseTarget(const Value &entry, Target &target) {
    if (!entry.IsObject() || !entry.HasMember("provider"))
        return false;
    const auto provider = AsString(entry["provider"]);
    if (provider == "aws") {
        if (!HasFields(entry, {"provider", "region", "instance_id", "actions"}, {"credential"}))
            return false;
        const auto region = AsString(entry["region"]);
        const auto id = AsString(entry["instance_id"]);
        if (!Name(region, 32) || !id.starts_with("i-") || (id.size() != 10 && id.size() != 19) ||
            !std::ranges::all_of(id.substr(2), [](char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            }))
            return false;
        target.provider = Cloud::Aws;
        target.region = region;
        target.instance = id;
    } else if (provider == "gcp") {
        if (!HasFields(entry, {"provider", "project", "zone", "instance", "actions"}, {"credential"}))
            return false;
        const auto project = AsString(entry["project"]);
        const auto zone = AsString(entry["zone"]);
        const auto id = AsString(entry["instance"]);
        if (!Name(project, 63) || !Name(zone, 63) || !Name(id, 63))
            return false;
        target.provider = Cloud::Gcp;
        target.project = project;
        target.zone = zone;
        target.instance = id;
    } else {
        return false;
    }

    const auto &actions = entry["actions"];
    if (!actions.IsArray() || actions.Empty() || actions.Size() > 5)
        return false;
    for (const auto &item : actions.GetArray()) {
        const auto action = AsString(item);
        unsigned bit;
        if (action == "start")
            bit = 1u << VmStart;
        else if (action == "stop")
            bit = 1u << VmStop;
        else if (action == "serial")
            bit = 1u << VmGetSerialOutput;
        else if (action == "state")
            bit = 1u << VmGetState;
        else if (action == "reboot" && target.provider == Cloud::Aws)
            bit = 1u << VmReboot;
        else if (action == "reset" && target.provider == Cloud::Gcp)
            bit = 1u << VmReset;
        else
            return false;
        if (target.actions & bit)
            return false;
        target.actions |= bit;
    }
    return true;
}

bool LoadIdentity(const CredentialConfig &source, Identity &identity) {
    switch (source.type) {
        case CredentialType::Ec2Instance:
        case CredentialType::GceInstance:
            return true;
        case CredentialType::AwsCredentialsFile:
            return LoadAwsCredentials(source.path, source.profile, identity.aws);
        case CredentialType::AwsSecretRef:
            return LoadAwsSecretCredential(source.alias, source.profile, identity.aws);
        case CredentialType::GcpSecretRef:
        case CredentialType::GcpServiceAccountFile: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (!loaded)
                return false;
            identity.google = std::make_unique<GoogleServiceAccountToken>(
                std::move(account), "https://www.googleapis.com/auth/compute");
            return true;
        }
    }
    return false;
}

} // namespace

bool LoadConfig(std::vector<Target> &targets) {
    std::string text;
    if (!cloud::ReadFile("system:/vm/config.json", 64 * 1024, text))
        return false;
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(text.data(), text.size());
    if (doc.HasParseError() || !cloud::HasFields(doc, {"version", "instances"}, {"credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 ||
        !doc["instances"].IsObject() || doc["instances"].MemberCount() > 64 ||
        !cloud::MakeConfigSettings().Resolve(doc))
        return false;

    cloud::CredentialMap credentials;
    if (!cloud::ParseCredentialMap(doc, credentials))
        return false;
    std::vector<std::pair<cloud::CredentialConfig, std::shared_ptr<Identity>>> identities;
    std::vector<Target> parsed;
    std::set<std::string_view> aliases;
    for (const auto &member : doc["instances"].GetObject()) {
        const auto alias = cloud::AsString(member.name);
        Target target{};
        cloud::CredentialConfig source;
        if (!cloud::ValidAlias(alias) || !aliases.insert(alias).second || !ParseTarget(member.value, target) ||
            !cloud::ResolveCredential(member.value, credentials, target.provider, source, true))
            return false;
        target.alias = alias;
        if (source.type != cloud::CredentialType::Ec2Instance && source.type != cloud::CredentialType::GceInstance) {
            const auto existing = std::ranges::find(identities, source, &decltype(identities)::value_type::first);
            if (existing != identities.end()) {
                target.identity = existing->second;
            } else {
                target.identity = std::make_shared<Identity>();
                if (!LoadIdentity(source, *target.identity))
                    return false;
                identities.emplace_back(std::move(source), target.identity);
            }
        }
        parsed.push_back(std::move(target));
    }

    targets = std::move(parsed);
    return true;
}

} // namespace kumo::vm
