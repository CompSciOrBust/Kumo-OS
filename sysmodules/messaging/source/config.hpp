#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace messaging {

inline constexpr std::size_t MaxConfigBytes = 64 * 1024;
inline constexpr std::size_t MaxAliasBytes = 64;

enum class Provider { Gcp, Aws, AwsSns };

struct AwsConfig {
    std::string type = "ec2_instance";
    std::string access_key_id, secret_access_key, session_token;
};

// Only regional HTTPS SQS queue URLs are accepted; custom endpoints are excluded.
bool ParseSnsTopic(std::string_view arn, std::string &host, std::string &region);
bool ParseSqsQueue(std::string_view url, std::string &host, std::string &region);
enum class DeliveryMode { Pull, Push };

struct PublisherConfig {
    std::string alias;
    Provider provider;
    std::string topic;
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
};

struct Config {
    bool push_enabled = false;
    AwsConfig aws;
    std::vector<PublisherConfig> publishers;
    std::vector<SubscriptionConfig> subscriptions;
};

bool ValidAlias(std::string_view alias);

// The output is replaced only after the entire configuration validates.
bool ParseConfig(std::string_view json, Config &out);

} // namespace messaging
