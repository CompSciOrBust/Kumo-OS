#include "credentials.hpp"
#include "gcp_pubsub.hpp"
#include "provider_support.hpp"
#include "push_auth.hpp"
#include <cloud_metadata/client.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/google_signer.hpp>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace messaging;

namespace {
unsigned exchanges = 0;
unsigned requests = 0;
unsigned metadata_calls = 0;
bool reject_exchange = false;
std::string expected_authorization;

constexpr auto config_json = R"({
  "version":1,
  "credentials":{"reader":{"type":"gcp_service_account_file","path":"system:/credentials/reader.json"}},
  "publishers":{"orders":{"provider":"gcp","topic":"projects/example/topics/orders",
    "credential":{"type":"gcp_service_account_file","path":"system:/credentials/writer.json"}}},
  "subscriptions":{"orders":{"provider":"gcp","mode":"pull","subscription":"projects/example/subscriptions/orders",
    "credential":"reader"}}
})";

void WriteKey(const char *name, const char *email) {
    std::ofstream file(std::string("system:/credentials/") + name + ".json");
    assert(file);
    file << R"({"type":"service_account","private_key_id":"fixture",)"
         << R"("private_key":"-----BEGIN PRIVATE KEY-----\nfixture","client_email":")" << email << "\"}";
}

std::string Claims(std::string_view email) {
    return kumo::cloud::Base64Url(
        R"({"iss":")" + std::string(email) +
        R"(","scope":"https://www.googleapis.com/auth/pubsub",)"
        R"("aud":"https://oauth2.googleapis.com/token","iat":1767225600,"exp":1767229200})");
}
} // namespace

Result messaging::InitializeMessagingCrypto() {
    return 0;
}

bool kumo::cloud::SignJwt(std::string_view, std::string_view, std::string &signature) {
    signature = "fixture";
    return true;
}

bool kumo::cloud::LoadAwsSecretCredential(std::string_view, std::string_view, AwsCredentials &) {
    return false;
}

bool kumo::cloud::LoadGoogleSecretCredential(std::string_view alias, ServiceAccount &out) {
    constexpr std::string_view key = R"({"type":"service_account","private_key_id":"fixture",)"
        R"("private_key":"-----BEGIN PRIVATE KEY-----\nfixture","client_email":"writer@example.invalid"})";
    return alias == "writer" && ValidateGoogleServiceAccount(key, out);
}

namespace cloud_metadata::client {
Result ConnectAuth(Service &) {
    ++metadata_calls;
    return 0;
}

Result GetGcpAccessToken(Service &, void *, size_t, Output &) {
    return 1;
}
} // namespace cloud_metadata::client

namespace messaging::detail {
HttpReply Perform(const std::string &url, const std::string *form, curl_slist *headers, long) {
    assert(form && headers);
    if (url == kumo::cloud::GoogleTokenUrl) {
        ++exchanges;
        assert(std::string_view(headers->data) == "Content-Type: application/x-www-form-urlencoded");
        if (reject_exchange)
            return {Status::Ok, 401, CURLE_OK, "{}", {}, {}};
        const auto form_has_claims = [&](std::string_view email) {
            return form->find("." + Claims(email) + ".fixture") != std::string::npos;
        };
        const auto token = form_has_claims("writer@example.invalid") ? "writer-token" : "reader-token";
        assert(form_has_claims("writer@example.invalid") || form_has_claims("reader@example.invalid"));
        return {Status::Ok,
                200,
                CURLE_OK,
                std::string(R"({"token_type":"Bearer","expires_in":60,"access_token":")") + token + "\"}",
                {},
                {}};
    }

    ++requests;
    assert(url.starts_with("https://pubsub.googleapis.com/v1/projects/example/"));
    assert(expected_authorization == headers->data);
    assert(headers->next && std::string_view(headers->next->data) == "Content-Type: application/json");
    if (url.ends_with(":publish"))
        return {Status::Ok, 200, CURLE_OK, R"({"messageIds":["published"]})", {}, {}};
    if (url.ends_with(":pull")) {
        return {
            Status::Ok,
            200,
            CURLE_OK,
            R"({"receivedMessages":[{"ackId":"receipt","message":{"messageId":"received","data":"aGk="}}]})",
            {},
            {}};
    }
    assert(url.ends_with(":acknowledge") || url.ends_with(":modifyAckDeadline"));
    assert(form->find("receipt") != form->npos);
    return {Status::Ok, 200, CURLE_OK, "{}", {}, {}};
}
} // namespace messaging::detail

int main() {
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory =
        std::filesystem::temp_directory_path() / ("horizon-messaging-gcp-" + std::to_string(id));
    assert(std::filesystem::create_directory(directory));
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(directory);
    std::filesystem::create_directories("system:/credentials");
    WriteKey("writer", "writer@example.invalid");

    Config config;
    std::string alias;
    assert(ParseConfig(config_json, config));
    assert(!LoadCredentials(config, alias) && alias == "orders");
    WriteKey("reader", "reader@example.invalid");
    assert(LoadCredentials(config, alias) && alias.empty());

    const auto &publisher = config.publishers[0];
    const auto &subscription = config.subscriptions[0];
    expected_authorization = "Authorization: Bearer writer-token";
    auto published = PublishGcp(publisher.identity.get(), publisher.topic, "hello", "");
    assert(published.status == Status::Ok && published.message_id == "published");
    expected_authorization = "Authorization: Bearer reader-token";
    Delivery delivery;
    assert(PullGcp(subscription.identity.get(), subscription.subscription, delivery) == Status::Ok);
    assert(delivery.ack_id == "receipt" && delivery.payload == "hi");
    for (const auto action : {Settlement::Ack, Settlement::Nack, Settlement::Extend})
        assert(SettleGcp(subscription.identity.get(), subscription.subscription, delivery.ack_id, action) ==
               Status::Ok);
    assert(exchanges == 2 && requests == 5 && metadata_calls == 0);

    assert(ParseConfig(config_json, config));
    assert(LoadCredentials(config, alias));
    reject_exchange = true;
    assert(PublishGcp(config.publishers[0].identity.get(), config.publishers[0].topic, "hello", "").status ==
           Status::Unavailable);
    assert(exchanges == 3 && requests == 5 && metadata_calls == 0);
    Config referenced;
    constexpr auto secret_config = R"({
        "version":1,
        "publishers":{"secret-orders":{"provider":"gcp","topic":"projects/example/topics/orders",
            "credential":{"type":"secret_ref","alias":"missing"}}}
    })";
    assert(ParseConfig(secret_config, referenced));
    assert(!LoadCredentials(referenced, alias) && alias == "secret-orders");
    referenced.publishers[0].credential.alias = "writer";
    assert(LoadCredentials(referenced, alias) && alias.empty());
    reject_exchange = false;
    expected_authorization = "Authorization: Bearer writer-token";
    assert(PublishGcp(referenced.publishers[0].identity.get(), referenced.publishers[0].topic, "hello", "").status ==
           Status::Ok);
    assert(exchanges == 4 && requests == 6 && metadata_calls == 0);
    kumo::cloud::ConfigSettings settings([](std::string_view key, std::string &out) {
        if (key == "TOPIC")
            out = "projects/example/topics/orders";
        else if (key == "SELECTOR")
            out = "writer";
        else
            return false;
        return true;
    });
    assert(ParseConfig(R"({
        "version":1,
        "credentials":{"writer":{"type":"gcp_service_account_file","path":"system:/credentials/writer.json"}},
        "publishers":{"orders":{"provider":"gcp","topic":{"setting":"TOPIC"},"credential":{"setting":"SELECTOR"}}}
    })", referenced, &alias, &settings));
    assert(referenced.publishers[0].topic == "projects/example/topics/orders");
    assert(LoadCredentials(referenced, alias));
    std::filesystem::current_path(cwd);
    std::filesystem::remove_all(directory);
    std::cout << "Pub/Sub credential loading, token exchange, identity selection and settlement passed\n";
}
