#include "config.hpp"
#include "vm_provider.hpp"

#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/credential_secret.hpp>

#include <cerrno>
#include <cstring>

namespace kumo::provision {
namespace {
using namespace kumo::cloud;

bool LoadIdentity(const Value &entry, const CredentialMap &credentials, Cloud provider, Config &config) {
    CredentialConfig source;
    if (!HasFields(entry, {}, {"credential"}) || !ResolveCredential(entry, credentials, provider, source, true))
        return false;
    switch (source.type) {
        case CredentialType::Ec2Instance:
        case CredentialType::GceInstance:
            return true;
        case CredentialType::AwsCredentialsFile:
            return LoadAwsCredentials(source.path, source.profile, config.aws);
        case CredentialType::AwsSecretRef:
            return LoadAwsSecretCredential(source.alias, source.profile, config.aws);
        case CredentialType::GcpServiceAccountFile:
        case CredentialType::GcpSecretRef: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (!loaded)
                return false;
            config.google = std::make_unique<GoogleServiceAccountToken>(
                std::move(account), "https://www.googleapis.com/auth/devstorage.full_control "
                                    "https://www.googleapis.com/auth/pubsub "
                                    "https://www.googleapis.com/auth/compute");
            return true;
        }
    }
    return false;
}

bool LoadTemplates(const Value &entries, Config &config) {
    if (!entries.IsObject() || entries.MemberCount() > 64)
        return false;
    for (const auto &entry : entries.GetObject()) {
        const auto alias = AsString(entry.name);
        const auto &value = entry.value;
        if (!ValidAlias(alias) || !value.IsObject() || !value.HasMember("provider"))
            return false;
        const auto provider = AsString(value["provider"]);
        VmTemplate item{};
        if (provider == "aws") {
            if (!HasFields(value, {"provider", "account", "region", "launch_template_id", "launch_template_version"}))
                return false;
            const auto account = AsString(value["account"]);
            const auto region = AsString(value["region"]);
            const auto source = AsString(value["launch_template_id"]);
            const auto version = AsString(value["launch_template_version"]);
            if (account.size() != 12 || !VmDigits(account, 12) || !VmRegion(region) ||
                !VmEc2Id(source, "lt-") || !VmDigits(version, 19) || version.front() == '0')
                return false;
            item.target.provider = ProvisionAws;
            std::memcpy(item.target.account, account.data(), account.size());
            std::memcpy(item.target.region, region.data(), region.size());
            std::memcpy(item.source, source.data(), source.size());
            std::memcpy(item.version, version.data(), version.size());
        } else if (provider == "gcp") {
            if (!HasFields(value, {"provider", "project", "zone", "instance_template"}))
                return false;
            const auto project = AsString(value["project"]);
            const auto zone = AsString(value["zone"]);
            const auto source = AsString(value["instance_template"]);
            const auto prefix = "projects/" + std::string(project) + "/global/instanceTemplates/";
            if (!VmProject(project) || !VmRegion(zone) || !source.starts_with(prefix) ||
                !VmGceName(source.substr(prefix.size())))
                return false;
            item.target.provider = ProvisionGcp;
            std::memcpy(item.target.project, project.data(), project.size());
            std::memcpy(item.target.zone, zone.data(), zone.size());
            std::memcpy(item.source, source.data(), source.size());
        } else {
            return false;
        }
        if (!config.vm_templates.emplace(alias, item).second)
            return false;
    }
    return true;
}

}

bool LoadConfig(Config &config) {
    constexpr char path[] = "system:/provision/config.json";
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), &std::fclose);
    if (!file)
        return errno == ENOENT;
    std::string text(64 * 1024 + 1, '\0');
    const auto size = std::fread(text.data(), 1, text.size(), file.get());
    if (std::ferror(file.get()) || size == text.size() || std::string_view(text.data(), size).find('\0') != text.npos)
        return false;

    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(text.data(), size);
    if (doc.HasParseError() || !HasFields(doc, {"version"}, {"providers", "credentials", "vm_templates"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 || !MakeConfigSettings().Resolve(doc))
        return false;
    CredentialMap credentials;
    if (!ParseCredentialMap(doc, credentials) ||
        (doc.HasMember("vm_templates") && !LoadTemplates(doc["vm_templates"], config)))
        return false;
    if (!doc.HasMember("providers"))
        return true;
    const auto &providers = doc["providers"];
    return HasFields(providers, {}, {"aws", "gcp"}) &&
           (!providers.HasMember("aws") || LoadIdentity(providers["aws"], credentials, Cloud::Aws, config)) &&
           (!providers.HasMember("gcp") || LoadIdentity(providers["gcp"], credentials, Cloud::Gcp, config));
}

}
