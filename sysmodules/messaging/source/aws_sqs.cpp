#include "aws_request.hpp"
#include "aws_sqs.hpp"
#include "gcp_pubsub.hpp"
#include "provider_support.hpp"
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace messaging {
using namespace detail;

namespace {
HttpReply RequestSqs(const RequestCredential *identity, std::string_view queue, const char *action,
                     const std::string &body, long timeout) {
    std::string host, region;
    if (!ParseSqsQueue(queue, host, region))
        return {};
    return RequestAws(identity, host, region, "sqs", "application/x-amz-json-1.0",
                      std::string("AmazonSQS.") + action, body, timeout);
}

Status SqsStatus(const HttpReply &reply) {
    if (reply.transport != Status::Ok)
        return reply.transport;
    if (reply.status == 200)
        return Status::Ok;
    if (reply.status == 404)
        return Status::NotFound;
    if (reply.status == 429)
        return Status::Unavailable;
    if (reply.status == 401 || reply.status == 403)
        return Status::AccessDenied;
    rapidjson::Document json;
    json.Parse(reply.body.data(), reply.body.size());
    if (!json.HasParseError() && json.IsObject()) {
        auto type = Field(json, "__type");
        const auto separator = type.find_last_of('#');
        if (separator != type.npos)
            type.remove_prefix(separator + 1);
        if (type == "AccessDenied" || type == "AccessDeniedException" || type == "InvalidSecurity" ||
            type == "ExpiredToken" || type == "InvalidClientTokenId" || type == "SignatureDoesNotMatch")
            return Status::AccessDenied;
        if (type == "QueueDoesNotExist" || type == "AWS.SimpleQueueService.NonExistentQueue")
            return Status::NotFound;
        if (type == "ReceiptHandleIsInvalid" || type == "MessageNotInflight")
            return Status::StaleReceipt;
        if (type == "RequestThrottled" || type == "KmsThrottled")
            return Status::Unavailable;
    }
    if (reply.status == 400)
        return Status::InvalidArgument;
    return Status::OutcomeUnknown;
}

using JsonWriter = rapidjson::Writer<rapidjson::StringBuffer>;

void QueueField(JsonWriter &writer, std::string_view queue) {
    writer.Key("QueueUrl");
    writer.String(queue.data(), queue.size());
}
} // namespace

PublishResult PublishSqs(const RequestCredential *identity, std::string_view queue, std::string_view payload,
                         std::string_view attributes) {
    if (payload.size() > MaxPayloadBytes || !ValidAttributes(attributes) ||
        (payload.empty() && attributes.empty()))
        return {Status::InvalidArgument, {}};
    const auto envelope = BuildAwsMessage(payload, attributes);
    rapidjson::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    QueueField(writer, queue);
    writer.Key("MessageBody");
    writer.String(envelope.data(), envelope.size());
    writer.EndObject();
    // Leave room in the bounded receive response for the receipt and provider fields.
    if (buffer.GetSize() > 56 * 1024)
        return {Status::InvalidArgument, {}};
    const auto reply = RequestSqs(identity, queue, "SendMessage", {buffer.GetString(), buffer.GetSize()}, 15);
    const auto status = SqsStatus(reply);
    if (status != Status::Ok)
        return {status, {}};
    rapidjson::Document json;
    json.Parse(reply.body.data(), reply.body.size());
    if (json.HasParseError() || !json.IsObject() || !HasUniqueFields(json))
        return {Status::OutcomeUnknown, {}};
    const auto id = Field(json, "MessageId");
    if (id.empty() || id.size() > MaxMessageIdBytes || id.contains('\0'))
        return {Status::OutcomeUnknown, {}};
    return {Status::Ok, std::string(id)};
}

Status PullSqs(const RequestCredential *identity, std::string_view queue, Delivery &out) {
    rapidjson::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    QueueField(writer, queue);
    writer.Key("MaxNumberOfMessages");
    writer.Uint(1);
    // Short long-polls keep the shared pull-worker pool responsive across aliases.
    writer.Key("WaitTimeSeconds");
    writer.Uint(1);
    writer.Key("VisibilityTimeout");
    writer.Uint(15);
    writer.EndObject();
    const auto reply =
        RequestSqs(identity, queue, "ReceiveMessage", {buffer.GetString(), buffer.GetSize()}, 5);
    if (const auto status = SqsStatus(reply); status != Status::Ok)
        return status;
    rapidjson::Document json;
    json.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(reply.body.data(),
                                                                                       reply.body.size());
    if (json.HasParseError() || !json.IsObject() || !HasUniqueFields(json))
        return Status::Unavailable;
    const auto messages = json.FindMember("Messages");
    if (messages == json.MemberEnd() || (messages->value.IsArray() && messages->value.Empty()))
        return Status::Pending;
    if (!messages->value.IsArray() || messages->value.Size() != 1 || !messages->value[0].IsObject())
        return Status::Unavailable;
    const auto &entry = messages->value[0];
    if (!HasUniqueFields(entry))
        return Status::Unavailable;
    Delivery delivery;
    delivery.ack_id = Field(entry, "ReceiptHandle");
    delivery.message_id = Field(entry, "MessageId");
    if (delivery.ack_id.empty() || delivery.ack_id.size() > 4096 || delivery.ack_id.contains('\0') ||
        delivery.message_id.empty() || delivery.message_id.size() > MaxMessageIdBytes ||
        delivery.message_id.contains('\0'))
        return Status::Unavailable;
    const auto body = Field(entry, "Body");
    if (body.empty())
        return Status::InvalidArgument;
    if (!ReadAwsMessage(body, delivery))
        return Status::InvalidArgument;
    out = std::move(delivery);
    return Status::Ok;
}

Status SettleSqs(const RequestCredential *identity, std::string_view queue, std::string_view receipt,
                 Settlement action) {
    if (receipt.empty() || receipt.size() > 4096 || receipt.contains('\0'))
        return Status::InvalidArgument;
    rapidjson::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    QueueField(writer, queue);
    writer.Key("ReceiptHandle");
    writer.String(receipt.data(), receipt.size());
    if (action != Settlement::Ack) {
        writer.Key("VisibilityTimeout");
        writer.Uint(action == Settlement::Extend ? 15 : 0);
    }
    writer.EndObject();
    return SqsStatus(RequestSqs(identity, queue,
                                action == Settlement::Ack ? "DeleteMessage" : "ChangeMessageVisibility",
                                {buffer.GetString(), buffer.GetSize()}, 2));
}

} // namespace messaging
