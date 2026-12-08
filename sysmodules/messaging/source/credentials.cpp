#include "credentials.hpp"
#include "push_auth.hpp"
#include "provider_support.hpp"
#include <kumo/cloud/google_auth.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <mutex>
#include <switch.h>

namespace messaging {
namespace {

bool ExchangeToken(const std::string &form, std::string &out) {
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, "Content-Type: application/x-www-form-urlencoded"), curl_slist_free_all);
    if (!headers)
        return false;
    auto response = detail::Perform(kumo::cloud::GoogleTokenUrl, &form, headers.get(), 5);
    if (response.transport != Status::Ok || response.status != 200)
        return false;
    out = std::move(response.body);
    return true;
}

} // namespace

class GoogleToken {
  public:
    explicit GoogleToken(kumo::cloud::ServiceAccount account)
        : source_(std::move(account), kumo::cloud::PubSubScope) {}

    bool Get(std::string &token) {
        std::scoped_lock lock(mutex_);
        u64 wall = 0;
        if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800 ||
            wall > INT64_MAX)
            return false;
        const auto monotonic = armTicksToNs(armGetSystemTick()) / 1'000'000'000;
        return source_.Get(static_cast<std::int64_t>(wall), monotonic, ExchangeToken, token);
    }

  private:
    kumo::Mutex mutex_;
    kumo::cloud::GoogleServiceAccountToken source_;
};

bool GetConfiguredGoogleToken(GoogleToken &source, std::string &token) {
    return source.Get(token);
}

namespace {
using namespace kumo::cloud;

bool LoadIdentity(const CredentialConfig &source, RequestCredential &identity) {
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
            if (R_FAILED(InitializeMessagingCrypto()))
                return false;
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (!loaded)
                return false;
            identity.google = std::make_shared<GoogleToken>(std::move(account));
            return true;
        }
    }
    return false;
}
} // namespace

bool ValidateCredentialSource(const CredentialConfig &source) {
    RequestCredential identity;
    if (source.type != CredentialType::AwsSecretRef || !source.profile.empty())
        return LoadIdentity(source, identity);
    auto typed = source;
    typed.type = CredentialType::GcpSecretRef;
    if (LoadIdentity(typed, identity))
        return true;
    typed.type = CredentialType::AwsSecretRef;
    typed.profile = "default";
    return LoadIdentity(typed, identity);
}

bool LoadCredentials(Config &config, std::string &invalid_alias, const Config *reuse) {
    std::vector<std::pair<CredentialConfig, std::shared_ptr<RequestCredential>>> loaded;
    if (reuse) {
        const auto keep = [&](const auto &entries) {
            for (const auto &entry : entries)
                if (entry.identity)
                    loaded.emplace_back(entry.credential, entry.identity);
        };
        keep(reuse->publishers);
        keep(reuse->subscriptions);
    }
    const auto load = [&](auto &entry) {
        const auto &source = entry.credential;
        if (source.type == CredentialType::Ec2Instance || source.type == CredentialType::GceInstance)
            return true;
        for (const auto &[existing, identity] : loaded) {
            if (source == existing) {
                entry.identity = identity;
                return true;
            }
        }

        invalid_alias = entry.alias;
        auto identity = std::make_shared<RequestCredential>();
        if (!LoadIdentity(source, *identity))
            return false;
        loaded.emplace_back(source, identity);
        entry.identity = std::move(identity);
        return true;
    };

    for (auto &entry : config.publishers)
        if (!load(entry))
            return false;
    for (auto &entry : config.subscriptions)
        if (!load(entry))
            return false;

    invalid_alias.clear();
    return true;
}

} // namespace messaging
