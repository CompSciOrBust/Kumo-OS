#include "aws_sqs.hpp"
#include "aws_request.hpp"
#include "provider_support.hpp"
#include <cloud_metadata/client.hpp>
#include <cloud_metadata/aws_signing.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <cassert>
#include <cstring>
#include <iostream>

using namespace messaging;
std::string sent, target, canonical_request;
detail::HttpReply next_reply{Status::Ok, 200, CURLE_OK, "{}", {}, {}};
unsigned metadata_calls = 0;
bool metadata_valid = true;

namespace cloud_metadata::client {
Result Connect(Service &) {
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

std::string ConfigJson(std::string_view aws = "") {
    return "{\"version\":1," + std::string(aws) +
           "\"subscriptions\":{\"jobs\":{\"provider\":\"aws\",\"mode\":\"pull\",\"subscription\":\"" + queue +
           "\"}}}";
}

void Reply(std::string body, long status = 200) {
    next_reply = {Status::Ok, status, CURLE_OK, std::move(body), {}, {}};
}

int main() {
    Config config;
    assert(ParseConfig(ConfigJson(), config));
    assert(config.aws.type == "ec2_instance" && config.subscriptions[0].provider == Provider::Aws);
    assert(ParseConfig(
        ConfigJson(
            R"("aws":{"type":"aws_access_key","access_key_id":"AKIATEST","secret_access_key":"secret","session_token":"session"},)"),
        config));
    assert(!ParseConfig(
        ConfigJson(
            R"("aws":{"type":"aws_access_key","access_key_id":"AKIATEST","secret_access_key":"bad\nkey"},)"),
        config));
    assert(config.aws.secret_access_key == "secret"); // failed parse is transactional
    assert(
        !ParseConfig(ConfigJson(R"("aws":{"type":"ec2_instance","secret_access_key":"secret"},)"), config));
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
    ConfigureAws(config.aws);
    Reply(R"({"MessageId":"id-1"})");
    const std::string binary("\0\xfftest", 6);
    auto result = PublishSqs(queue, binary, R"({"event":"abc"})");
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
    assert(PullSqs(queue, delivery) == Status::Ok && delivery.payload == binary &&
           delivery.attributes == R"({"event":"abc"})");
    assert(target == "AmazonSQS.ReceiveMessage");
    request.Parse(sent.c_str());
    assert(request["WaitTimeSeconds"].GetUint() == 1 && request["VisibilityTimeout"].GetUint() == 15);
    Reply("{}");
    assert(PullSqs(queue, delivery) == Status::Pending);
    Reply(R"({"Messages":[{"MessageId":"id","ReceiptHandle":"r"}]})");
    assert(PullSqs(queue, delivery) == Status::InvalidArgument);
    Reply(R"({"Messages":{}})");
    assert(PullSqs(queue, delivery) == Status::Unavailable);
    Reply(R"({"Messages":[{"MessageId":"external","ReceiptHandle":"r","Body":"plain text"}]})");
    assert(PullSqs(queue, delivery) == Status::Ok && delivery.payload == "plain text");
    Reply(
        R"({"Messages":[{"MessageId":"bad","ReceiptHandle":"r","Body":"{\"kumo_messaging\":1,\"data\":\"!!!=\"}"}]})");
    assert(PullSqs(queue, delivery) == Status::InvalidArgument && delivery.payload == "plain text");
    Reply("{}");
    assert(SettleSqs(queue, "receipt", Settlement::Ack) == Status::Ok && target == "AmazonSQS.DeleteMessage");
    assert(SettleSqs(queue, "receipt", Settlement::Nack) == Status::Ok);
    request.Parse(sent.c_str());
    assert(request["VisibilityTimeout"].GetUint() == 0);
    assert(SettleSqs(queue, "receipt", Settlement::Extend) == Status::Ok);
    request.Parse(sent.c_str());
    assert(request["VisibilityTimeout"].GetUint() == 15);
    Reply(R"({"__type":"ReceiptHandleIsInvalid"})", 400);
    assert(SettleSqs(queue, "receipt", Settlement::Ack) == Status::StaleReceipt);
    Reply(R"({"__type":"AccessDeniedException"})", 400);
    assert(PullSqs(queue, delivery) == Status::AccessDenied);
    Reply(R"({"__type":"RequestThrottled"})", 400);
    assert(PullSqs(queue, delivery) == Status::Unavailable);
    Reply("broken");
    assert(PublishSqs(queue, binary, "").status == Status::OutcomeUnknown);
    next_reply.transport = Status::OutcomeUnknown;
    assert(PublishSqs(queue, binary, "").status == Status::OutcomeUnknown);
    assert(PublishSqs(queue, std::string(MaxPayloadBytes + 1, 'x'), "").status == Status::InvalidArgument);
    ConfigureAws({});
    Reply("{}");
    assert(PullSqs(queue, delivery) == Status::Pending && metadata_calls == 1);
    assert(PullSqs(queue, delivery) == Status::Pending && metadata_calls == 2);
    metadata_valid = false;
    assert(PullSqs(queue, delivery) == Status::Unavailable && metadata_calls == 3);
    // Existing GCP configuration still parses alongside AWS.
    assert(ParseConfig(
        R"({"version":1,"publishers":{"jobs":{"provider":"gcp","topic":"projects/example/topics/jobs"}}})",
        config));
    std::cout << "SQS configuration, signing requests, codecs, credentials and settlement passed\n";
}
