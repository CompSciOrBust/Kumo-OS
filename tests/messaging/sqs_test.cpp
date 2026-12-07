#include "aws_sqs.hpp"
#include "credentials.hpp"
#include "provider_support.hpp"
#include <cloud_metadata/client.hpp>
#include <cloud_metadata/aws_signing.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cassert>
#include <cstring>
#include <iostream>

// These transport fixtures exercise AWS requests only.
bool messaging::GetConfiguredGoogleToken(GoogleToken &, std::string &) {
    assert(false);
    return false;
}

using namespace messaging;
std::string sent, target, canonical_request;
detail::HttpReply next_reply{Status::Ok, 200, CURLE_OK, "{}", {}, {}};
unsigned metadata_calls = 0;
bool metadata_valid = true;

namespace cloud_metadata::client {
Result ConnectAuth(Service &) {
    return 0;
}

Result GetGcpAccessToken(Service &, void *, size_t, Output &) {
    return 1;
}

Result GetAwsCredentials(Service &, void *buffer, size_t, Output &out) {
    ++metadata_calls;
    const std::string json =
        metadata_valid ? R"({"AccessKeyId":"AKIAMETADATA","SecretAccessKey":"secret","Token":"temporary"})"
                       : "{}";
    std::memcpy(buffer, json.data(), json.size());
    out.bytes_written = json.size();
    out.extra = 1;
    return 0;
}

bool SignAwsV4(std::string_view key, std::string_view secret, std::string_view stamp, std::string_view region,
               std::string_view service, std::string_view canonical, std::string_view headers,
               std::string &authorization) {
    assert(!key.empty() && secret == "secret" && stamp.size() == 16);
    assert(region == "us-east-1" && service == "sqs");
    assert(headers.find("x-amz-target") != headers.npos);
    canonical_request = canonical;
    authorization = "fixture";
    return true;
}
} // namespace cloud_metadata::client

namespace messaging::detail {
HttpReply Perform(const std::string &url, const std::string *body, curl_slist *headers, long timeout) {
    assert(url == "https://sqs.us-east-1.amazonaws.com/" && timeout >= 2);
    sent = *body;
    for (auto *h = headers; h; h = h->next) {
        std::string_view value(h->data);
        if (value.starts_with("X-Amz-Target: "))
            target = value.substr(14);
    }
    return next_reply;
}
} // namespace messaging::detail

const std::string queue = "https://sqs.us-east-1.amazonaws.com/123456789012/jobs";

std::string ConfigJson(std::string_view root = "", std::string_view selection = "") {
    return "{\"version\":1," + std::string(root) +
           "\"subscriptions\":{\"jobs\":{\"provider\":\"aws\",\"mode\":\"pull\",\"subscription\":\"" + queue +
           "\"" + std::string(selection) + "}}}";
}

void Reply(std::string body, long status = 200) {
    next_reply = {Status::Ok, status, CURLE_OK, std::move(body), {}, {}};
}

int main() {
    Config config;
    assert(ParseConfig(ConfigJson(), config));
    using kumo::cloud::CredentialType;
    assert(config.subscriptions[0].credential.type == CredentialType::Ec2Instance);
    assert(config.subscriptions[0].provider == Provider::Aws);
    assert(ParseConfig(
        ConfigJson(
            R"("credentials":{"worker":{"type":"aws_credentials_file","path":"system:/credentials/aws"}},)",
            R"(,"credential":"worker")"),
        config));
    assert(config.subscriptions[0].credential.type == CredentialType::AwsCredentialsFile);
    assert(config.subscriptions[0].credential.profile == "default");
    std::string alias;
    assert(!ParseConfig(ConfigJson("", R"(,"credential":"missing")"), config, &alias));
    assert(alias == "jobs" && config.subscriptions[0].credential.profile == "default");
    assert(!ParseConfig(ConfigJson("", R"(,"credential":{"type":"gce_instance"})"), config));
    assert(!ParseConfig(ConfigJson(R"("aws":{"type":"ec2_instance"},)"), config));
    auto invalid = ConfigJson();
    invalid.replace(invalid.find("pull"), 4, "push");
    assert(!ParseConfig(invalid, config));
    std::string host, region;
    for (const auto &url : {"http://sqs.us-east-1.amazonaws.com/123456789012/jobs",
                            "https://sqs.us-east-1.amazonaws.com.evil/123456789012/jobs",
                            "https://sqs.us-east-1.amazonaws.com/123/jobs",
                            "https://sqs.us-east-1.amazonaws.com/123456789012/jobs?x=1",
                            "https://sqs.us-east-1.amazonaws.com/123456789012/jobs.fifo"})
        assert(!ParseSqsQueue(url, host, region));
    assert(ParseSqsQueue("https://sqs.cn-north-1.amazonaws.com.cn/123456789012/jobs", host, region));
    RequestCredential identity{{"AKIATEST", "secret", "session"}, {}};
    Reply(R"({"MessageId":"id-1"})");
    const std::string binary("\0\xfftest", 6);
    auto result = PublishSqs(&identity, queue, binary, R"({"event":"abc"})");
    assert(result.status == Status::Ok && result.message_id == "id-1" && metadata_calls == 0);
    assert(target == "AmazonSQS.SendMessage");
    assert(canonical_request == "POST\n/\n\ncontent-type:application/x-amz-json-1.0\n"
                                "host:sqs.us-east-1.amazonaws.com\nx-amz-date:20260101T000000Z\n"
                                "x-amz-security-token:session\nx-amz-target:AmazonSQS.SendMessage\n\n"
                                "content-type;host;x-amz-date;x-amz-security-token;x-amz-target\n" +
                                    std::string(64, '0'));
    assert(canonical_request.find("x-amz-security-token:session\n") != std::string::npos);
    rapidjson::Document request;
    request.Parse(sent.c_str());
    assert(std::string(request["QueueUrl"].GetString()) == queue);
    const std::string envelope = request["MessageBody"].GetString();
    rapidjson::StringBuffer response;
    rapidjson::Writer writer(response);
    writer.StartObject();
    writer.Key("Messages");
    writer.StartArray();
    writer.StartObject();
    writer.Key("MessageId");
    writer.String("id-1");
    writer.Key("ReceiptHandle");
    writer.String("receipt");
    writer.Key("Body");
    writer.String(envelope.c_str());
    writer.EndObject();
    writer.EndArray();
    writer.EndObject();
    Reply(response.GetString());
    Delivery delivery;
    assert(PullSqs(&identity, queue, delivery) == Status::Ok && delivery.payload == binary &&
           delivery.attributes == R"({"event":"abc"})");
    assert(target == "AmazonSQS.ReceiveMessage");
    request.Parse(sent.c_str());
    assert(request["WaitTimeSeconds"].GetUint() == 1 && request["VisibilityTimeout"].GetUint() == 15);
    Reply("{}");
    assert(PullSqs(&identity, queue, delivery) == Status::Pending);
    Reply(R"({"Messages":[{"MessageId":"id","ReceiptHandle":"r"}]})");
    assert(PullSqs(&identity, queue, delivery) == Status::InvalidArgument);
    Reply(R"({"Messages":{}})");
    assert(PullSqs(&identity, queue, delivery) == Status::Unavailable);
    Reply(R"({"Messages":[{"MessageId":"external","ReceiptHandle":"r","Body":"plain text"}]})");
    assert(PullSqs(&identity, queue, delivery) == Status::Ok && delivery.payload == "plain text");
    Reply(
        R"({"Messages":[{"MessageId":"bad","ReceiptHandle":"r","Body":"{\"kumo_messaging\":1,\"data\":\"!!!=\"}"}]})");
    assert(PullSqs(&identity, queue, delivery) == Status::InvalidArgument &&
           delivery.payload == "plain text");
    Reply("{}");
    assert(SettleSqs(&identity, queue, "receipt", Settlement::Ack) == Status::Ok &&
           target == "AmazonSQS.DeleteMessage");
    assert(SettleSqs(&identity, queue, "receipt", Settlement::Nack) == Status::Ok);
    request.Parse(sent.c_str());
    assert(request["VisibilityTimeout"].GetUint() == 0);
    assert(SettleSqs(&identity, queue, "receipt", Settlement::Extend) == Status::Ok);
    request.Parse(sent.c_str());
    assert(request["VisibilityTimeout"].GetUint() == 15);
    Reply(R"({"__type":"ReceiptHandleIsInvalid"})", 400);
    assert(SettleSqs(&identity, queue, "receipt", Settlement::Ack) == Status::StaleReceipt);
    Reply(R"({"__type":"AccessDeniedException"})", 400);
    assert(PullSqs(&identity, queue, delivery) == Status::AccessDenied);
    Reply(R"({"__type":"RequestThrottled"})", 400);
    assert(PullSqs(&identity, queue, delivery) == Status::Unavailable);
    Reply("broken");
    assert(PublishSqs(&identity, queue, binary, "").status == Status::OutcomeUnknown);
    next_reply.transport = Status::OutcomeUnknown;
    assert(PublishSqs(&identity, queue, binary, "").status == Status::OutcomeUnknown);
    assert(PublishSqs(&identity, queue, std::string(MaxPayloadBytes + 1, 'x'), "").status ==
           Status::InvalidArgument);
    Reply("{}");
    assert(PullSqs(nullptr, queue, delivery) == Status::Pending && metadata_calls == 1);
    assert(PullSqs(nullptr, queue, delivery) == Status::Pending && metadata_calls == 2);
    metadata_valid = false;
    assert(PullSqs(nullptr, queue, delivery) == Status::Unavailable && metadata_calls == 3);
    // A publisher and a pull subscription can select different Google identities.
    assert(ParseConfig(R"({
        "version":1,
        "credentials":{"google":{"type":"gcp_service_account_file","path":"system:/credentials/writer.json"}},
        "publishers":{"jobs":{"provider":"gcp","topic":"projects/example/topics/jobs","credential":"google"}},
        "subscriptions":{"jobs":{"provider":"gcp","mode":"pull","subscription":"projects/other/subscriptions/jobs",
          "credential":{"type":"gcp_service_account_file","path":"system:/credentials/reader.json"}}}
    })",
                       config));
    assert(config.publishers[0].credential.path == "system:/credentials/writer.json");
    assert(config.subscriptions[0].credential.path == "system:/credentials/reader.json");
    assert(ParseConfig(R"({"version":1,"subscriptions":{"jobs":{"provider":"gcp","mode":"push",
        "subscription":"projects/example/subscriptions/jobs","push":{"path":"/api/v1/messaging/jobs",
        "service_account_email":"push@example.invalid","audience":"receiver"}}}})",
                       config));
    assert(config.subscriptions[0].push.service_account_email == "push@example.invalid");
    std::cout << "SQS configuration, signing requests, codecs, credentials and settlement passed\n";
}
