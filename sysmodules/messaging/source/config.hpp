#pragma once

#include <kumo/cloud/credential_config.hpp>
#include <messaging/protocol.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kumo::cloud { class ConfigSettings; }

namespace messaging {

inline constexpr std::size_t MaxAliasBytes = 64;

enum class Provider { Gcp, Aws, AwsSns };

struct RequestCredential;

// Only regional HTTPS SQS queue URLs are accepted; custom endpoints are excluded.
bool ParseSnsTopic(std::string_view arn, std::string &host, std::string &region);
bool ParseSqsQueue(std::string_view url, std::string &host, std::string &region);
enum class DeliveryMode { Pull, Push };

struct PublisherConfig {
    std::string alias;
    Provider provider;
    std::string topic;
    kumo::cloud::CredentialConfig credential;
    std::shared_ptr<RequestCredential> identity;
};

struct PushConfig {
    std::string path;
    std::string audience;
    std::string service_account_email;
};

struct SubscriptionConfig {
    std::string alias;
    Provider provider;
    DeliveryMode mode;
    std::string subscription;
    PushConfig push;
    kumo::cloud::CredentialConfig credential;
    std::shared_ptr<RequestCredential> identity;
};

struct Config {
    bool push_enabled = false;
    std::vector<PublisherConfig> publishers;
    std::vector<SubscriptionConfig> subscriptions;
};

bool ValidAlias(std::string_view alias);

// The output is replaced only after the entire configuration validates.
bool ParseConfigDocument(const rapidjson::Document &document, Config &out, std::string *invalid_alias = nullptr);

bool ParseConfig(std::string_view json, Config &out, std::string *invalid_alias = nullptr,
                 kumo::cloud::ConfigSettings *settings = nullptr);

} // namespace messaging
