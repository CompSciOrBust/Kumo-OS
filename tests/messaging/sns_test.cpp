#include "aws_sns.hpp"
#include "aws_sqs.hpp"
#include "credentials.hpp"
#include "provider_support.hpp"
#include "sns_message.hpp"
#include <cloud_metadata/client.hpp>
#include <cloud_metadata/aws_signing.hpp>
#include <psa/crypto.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cassert>
#include <fstream>
#include <iostream>

// These transport fixtures exercise AWS requests only.
bool messaging::GetConfiguredGoogleToken(GoogleToken &, std::string &) {
    assert(false);
    return false;
}

using namespace messaging;
const std::string topic = "arn:aws:sns:us-east-1:123456789012:jobs";
std::string sent, canonical_request;
detail::HttpReply response{Status::Ok, 200, CURLE_OK, "", {}, {}};

namespace cloud_metadata::client {
Result ConnectAuth(Service &) {
    return 1;
}

Result GetGcpAccessToken(Service &, void *, size_t, Output &) {
    return 1;
}

Result GetAwsCredentials(Service &, void *, size_t, Output &) {
    return 1;
}

bool SignAwsV4(std::string_view key, std::string_view secret, std::string_view, std::string_view region,
               std::string_view service, std::string_view canonical, std::string_view headers,
               std::string &authorization) {
    assert(key == "AKIATEST" && secret == "secret" && region == "us-east-1" && service == "sns");
    assert(headers == "content-type;host;x-amz-date");
    canonical_request = canonical;
    authorization = "fixture";
    return true;
}
} // namespace cloud_metadata::client

namespace messaging::detail {
HttpReply Perform(const std::string &url, const std::string *body, curl_slist *headers, long) {
    assert(url == "https://sns.us-east-1.amazonaws.com/");
    for (auto *h = headers; h; h = h->next)
        assert(!std::string_view(h->data).starts_with("X-Amz-Target:"));
    sent = *body;
    return response;
}
} // namespace messaging::detail

std::string Read(const std::string &path) {
    std::ifstream stream(path);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

std::string Change(std::string json, const char *field, const char *value) {
    rapidjson::Document doc;
    doc.Parse(json.c_str());
    doc[field].SetString(value, doc.GetAllocator());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer writer(buffer);
    doc.Accept(writer);
    return {buffer.GetString(), buffer.GetSize()};
}

int main(int argc, char **argv) {
    assert(argc == 2 && psa_crypto_init() == PSA_SUCCESS);
    std::string directory(argv[1]);
    const auto now = std::stoull(Read(directory + "/now.txt"));
    const auto pem = Read(directory + "/cert.pem");
    for (const auto *type : {"Notification", "SubscriptionConfirmation", "UnsubscribeConfirmation"}) {
        for (unsigned version : {1u, 2u}) {
            auto json = Read(directory + "/" + type + "-" + std::to_string(version) + ".json");
            SnsMessage message;
            assert(ParseSnsMessage(json, topic, now, message));
            assert(message.canonical.ends_with(std::string("Type\n") + type + "\n"));
            assert(VerifySnsSignature(message, pem, now));
            assert(!VerifySnsSignature(message, pem, now + 3 * 86400));
            message.canonical += "tampered";
            assert(!VerifySnsSignature(message, pem, now));
            assert(ParseSnsMessage(json, topic, now, message));
            message.signature[0] ^= 1;
            assert(!VerifySnsSignature(message, pem, now));
            assert(!ParseSnsMessage(json, topic + "-wrong", now, message));
            assert(!ParseSnsMessage(json, topic, now + 3 * 86400, message));
            assert(
                !ParseSnsMessage(Change(json, "Timestamp", "2200-02-30T00:00:00.000Z"), topic, now, message));
            for (const auto *url :
                 {"http://sns.us-east-1.amazonaws.com/"
                  "SimpleNotificationService-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.pem",
                  "https://sns.us-east-1.amazonaws.com.evil/"
                  "SimpleNotificationService-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.pem",
                  "https://sns.us-west-2.amazonaws.com/"
                  "SimpleNotificationService-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.pem",
                  "https://sns.us-east-1.amazonaws.com/SimpleNotificationService-../../secret.pem",
                  "https://sns.us-east-1.amazonaws.com/"
                  "SimpleNotificationService-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.pem?redirect=evil"})
                assert(!ParseSnsMessage(Change(json, "SigningCertURL", url), topic, now, message));
            assert(!ParseSnsMessage(Change(json, "SignatureVersion", "3"), topic, now, message));
            assert(!ParseSnsMessage(Change(json, "Signature", "!"), topic, now, message));
            if (std::string_view(type) == "Notification") {
                assert(ParseSnsMessage(json, topic, now, message));
                assert(message.delivery.payload == std::string("\0\xffSNS\n", 6));
                assert(message.delivery.attributes == R"({"event":"fixture"})");
                assert(!ParseSnsMessage(Change(json, "Message", R"({"kumo_messaging":1,"data":"!!!="})"),
                                        topic, now, message));
            }
            json.insert(1, "\"Type\":\"Notification\",");
            assert(!ParseSnsMessage(json, topic, now, message));
        }
    }
    for (unsigned version : {1u, 2u}) {
        SnsMessage message;
        assert(
            ParseSnsMessage(Read(directory + "/Notification-NoSubject-" + std::to_string(version) + ".json"),
                            topic, now, message));
        assert(VerifySnsSignature(message, pem, now));
    }
    Config config;
    assert(ParseConfig(
        R"({"version":1,"push_enabled":true,"publishers":{"jobs":{"provider":"aws",)"
        R"("topic":"arn:aws:sns:us-east-1:123456789012:jobs"}},)"
        R"("subscriptions":{"events":{"provider":"aws","mode":"push",)"
        R"("subscription":"arn:aws:sns:us-east-1:123456789012:jobs",)"
        R"("push":{"path":"/api/v1/messaging/events"}}}})",
        config));
    assert(config.publishers[0].provider == Provider::AwsSns &&
           config.subscriptions[0].provider == Provider::AwsSns);
    assert(ParseConfig(
        R"({"version":1,"subscriptions":{"one":{"provider":"aws","mode":"push",)"
        R"("subscription":"arn:aws:sns:us-east-1:123456789012:jobs",)"
        R"("push":{"path":"/api/v1/messaging/one"}},"two":{"provider":"aws","mode":"push",)"
        R"("subscription":"arn:aws:sns:us-east-1:123456789012:jobs",)"
        R"("push":{"path":"/api/v1/messaging/two"}}}})",
        config));
    auto invalid =
        R"({"version":1,"subscriptions":{"events":{"provider":"aws","mode":"pull",)"
        R"("subscription":"arn:aws:sns:us-east-1:123456789012:jobs"}}})";
    assert(!ParseConfig(invalid, config));
    std::string host, region;
    for (const auto *arn :
         {"arn:aws:sns:us-east-1:123456789012:jobs.fifo", "arn:aws:sns:cn-north-1:123456789012:jobs",
          "arn:aws:sns:us-east-1:123456789012:jobs:subscription", "arn:aws:sns:us-east-1:123:jobs"})
        assert(!ParseSnsTopic(arn, host, region));
    assert(ParseSnsTopic("arn:aws-cn:sns:cn-north-1:123456789012:jobs", host, region));
    assert(host == "sns.cn-north-1.amazonaws.com.cn");
    const RequestCredential identity{{"AKIATEST", "secret", ""}, {}};
    response.body =
        "<PublishResponse><PublishResult><MessageId>id-1</MessageId></PublishResult></PublishResponse>";
    const auto result = PublishSns(&identity, topic, std::string("\0\xff", 2), R"({"event":"fixture"})");
    assert(result.status == Status::Ok && result.message_id == "id-1");
    assert(sent.starts_with("Action=Publish&Message=%7B") && sent.ends_with("&Version=2010-03-31"));
    assert(sent.find("TopicArn=arn%3Aaws%3Asns%3Aus-east-1%3A123456789012%3Ajobs") != std::string::npos);
    assert(canonical_request.starts_with(
        "POST\n/\n\ncontent-type:application/x-www-form-urlencoded\nhost:sns.us-east-1.amazonaws.com\n"));
    response.body = "<ConfirmSubscriptionResponse><SubscriptionArn>" + topic +
                    ":uuid</SubscriptionArn></ConfirmSubscriptionResponse>";
    assert(ConfirmSnsSubscription(&identity, topic, "a+b&token") == Status::Ok);
    assert(sent.find("AuthenticateOnUnsubscribe=true&Token=a%2Bb%26token") != std::string::npos);
    response.body = "<SubscriptionArn>arn:aws:sns:us-east-1:123456789012:wrong:uuid</SubscriptionArn>";
    assert(ConfirmSnsSubscription(&identity, topic, "token") == Status::OutcomeUnknown);
    response.body = "<MessageId>one</MessageId><MessageId>two</MessageId>";
    assert(PublishSns(&identity, topic, "payload", "").status == Status::OutcomeUnknown);
    response.status = 403;
    assert(PublishSns(&identity, topic, "payload", "").status == Status::AccessDenied);
    response.status = 500;
    assert(PublishSns(&identity, topic, "payload", "").status == Status::OutcomeUnknown);
    std::cout << "SNS configuration, Query requests, signed canonical fields, RSA v1/v2, tampering and "
                 "certificate restrictions passed\n";
}
