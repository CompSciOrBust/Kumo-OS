#include "config.hpp"

#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/credential_secret.hpp>

#include <cerrno>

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
                                    "https://www.googleapis.com/auth/pubsub");
            return true;
        }
    }
    return false;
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
    if (doc.HasParseError() || !HasFields(doc, {"version"}, {"providers", "credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 || !MakeConfigSettings().Resolve(doc))
        return false;
    CredentialMap credentials;
    if (!ParseCredentialMap(doc, credentials))
        return false;
    if (!doc.HasMember("providers"))
        return true;
    const auto &providers = doc["providers"];
    return HasFields(providers, {}, {"aws", "gcp"}) &&
           (!providers.HasMember("aws") || LoadIdentity(providers["aws"], credentials, Cloud::Aws, config)) &&
           (!providers.HasMember("gcp") || LoadIdentity(providers["gcp"], credentials, Cloud::Gcp, config));
}

}
