#include "gcp_pubsub.hpp"
#include "platform.hpp"

#include <cloud_metadata/client.hpp>
#include <curl/curl.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <set>

namespace messaging {
namespace {

struct HttpReply {
    Status transport = Status::Unavailable;
    long status = 0;
    CURLcode curl_code = CURLE_OK;
    std::string body;
    std::string cache_control;
    std::string age;
};

constexpr std::size_t MaxResponseBytes = 64 * 1024;

std::string Base64(std::string_view input) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve((input.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < input.size(); i += 3) {
        const auto remaining = input.size() - i;
        const unsigned a = static_cast<unsigned char>(input[i]);
        const unsigned b = remaining > 1 ? static_cast<unsigned char>(input[i + 1]) : 0;
        const unsigned c = remaining > 2 ? static_cast<unsigned char>(input[i + 2]) : 0;
        output.push_back(alphabet[a >> 2]);
        output.push_back(alphabet[((a & 3) << 4) | (b >> 4)]);
        output.push_back(remaining > 1 ? alphabet[((b & 15) << 2) | (c >> 6)] : '=');
        output.push_back(remaining > 2 ? alphabet[c & 63] : '=');
    }
    return output;
}

std::string BuildBody(std::string_view payload, std::string_view attributes_json) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer writer(buffer);
    writer.StartObject();
    writer.Key("messages");
    writer.StartArray();
    writer.StartObject();
    if (!payload.empty()) {
        const auto data = Base64(payload);
        writer.Key("data");
        writer.String(data.data(), data.size());
    }
    if (!attributes_json.empty()) {
        writer.Key("attributes");
        writer.RawValue(attributes_json.data(), attributes_json.size(), rapidjson::kObjectType);
    }
    writer.EndObject();
    writer.EndArray();
    writer.EndObject();
    return {buffer.GetString(), buffer.GetSize()};
}

bool GetAuthorization(std::string &authorization) {
    Service metadata{};
    if (!HasService("cld:meta") || R_FAILED(cloud_metadata::client::Connect(metadata)))
        return false;
    std::array<char, 8192> token{};
    cloud_metadata::Output reply{};
    const auto result = cloud_metadata::client::GetGcpAccessToken(metadata, token.data(), token.size(), reply);
    serviceClose(&metadata);

    const bool valid = R_SUCCEEDED(result) && !reply.status && reply.extra &&
                       reply.bytes_written && reply.bytes_written <= token.size() &&
                       std::all_of(token.begin(), token.begin() + reply.bytes_written,
                                   [](char ch) { return ch >= '!' && ch <= '~'; });
    if (valid) {
        authorization = "Authorization: Bearer ";
        authorization.append(token.data(), reply.bytes_written);
    }
    for (volatile char &byte : token)
        byte = 0;
    return valid;
}

std::string ResourceUrl(std::string_view resource, std::string_view action) {
    std::string url = "https://pubsub.googleapis.com/v1/";
    for (char ch : resource) {
        // Escape a literal percent so the HTTP parser cannot decode it as a path separator.
        if (ch == '%')
            url += "%25";
        else
            url += ch;
    }
    url += action;
    return url;
}

std::size_t ReadResponse(char *data, std::size_t size, std::size_t count, void *context) {
    auto &body = *static_cast<std::string *>(context);
    if (size && count > (MaxResponseBytes - body.size()) / size)
        return 0;
    const auto bytes = size * count;
    body.append(data, bytes);
    return bytes;
}

void ReportAccessDenied(long status, std::string_view body) {
    // Provider text can contain resource names or request data. Only log a
    // bounded set of documented machine-readable reasons.
    constexpr std::string_view known[] = {
        "ACCESS_TOKEN_SCOPE_INSUFFICIENT", "ACCESS_TOKEN_TYPE_UNSUPPORTED", "IAM_PERMISSION_DENIED",
        "SERVICE_DISABLED", "CREDENTIALS_MISSING", "CREDENTIALS_INVALID", "CONSUMER_INVALID",
    };
    std::string_view reason = "unspecified";
    rapidjson::Document json;
    json.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data(), body.size());
    if (!json.HasParseError() && json.IsObject() && json.HasMember("error") && json["error"].IsObject()) {
        const auto &error = json["error"];
        if (error.HasMember("details") && error["details"].IsArray()) {
            for (const auto &detail : error["details"].GetArray()) {
                if (!detail.IsObject() || !detail.HasMember("reason") || !detail["reason"].IsString())
                    continue;
                const auto &value = detail["reason"];
                const std::string_view candidate(value.GetString(), value.GetStringLength());
                if (std::ranges::find(known, candidate) != std::end(known)) {
                    reason = candidate;
                    break;
                }
            }
        }
    }
    char message[128];
    const auto size = std::snprintf(message, sizeof(message), "[messaging] Pub/Sub access denied (HTTP %ld, %.*s)\n",
                                    status, static_cast<int>(reason.size()), reason.data());
    if (size > 0 && static_cast<std::size_t>(size) < sizeof(message))
        svcOutputDebugString(message, size);
}

PublishResult ParseResponse(long status, const std::string &body) {
    if (status == 401 || status == 403) {
        ReportAccessDenied(status, body);
        return {Status::AccessDenied, {}};
    }
    if (status == 404)
        return {Status::NotFound, {}};
    if (status == 400)
        return {Status::InvalidArgument, {}};
    if (status != 200)
        return {Status::OutcomeUnknown, {}};

    rapidjson::Document json;
    json.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data(), body.size());
    if (json.HasParseError() || !json.IsObject() || !json.HasMember("messageIds"))
        return {Status::OutcomeUnknown, {}};
    const auto &ids = json["messageIds"];
    if (!ids.IsArray() || ids.Size() != 1 || !ids[0].IsString())
        return {Status::OutcomeUnknown, {}};
    const std::string_view id(ids[0].GetString(), ids[0].GetStringLength());
    if (id.empty() || id.size() > MaxMessageIdBytes || id.contains('\0'))
        return {Status::OutcomeUnknown, {}};
    return {Status::Ok, std::string(id)};
}

} // namespace

bool ValidAttributes(std::string_view json) {
    if (json.empty())
        return true;
    if (json.size() > MaxAttributesBytes || json.contains('\0'))
        return false;

    rapidjson::Document attrs;
    attrs.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(json.data(), json.size());
    if (attrs.HasParseError() || !attrs.IsObject() || attrs.ObjectEmpty() || attrs.MemberCount() > 32)
        return false;
    std::set<std::string_view> keys;
    for (const auto &member : attrs.GetObject()) {
        const std::string_view key(member.name.GetString(), member.name.GetStringLength());
        if (key.empty() || key.size() > 256 || key.contains('\0') || !member.value.IsString() ||
            member.value.GetStringLength() > 1024 || !keys.insert(key).second)
            return false;
    }
    return true;
}

namespace {
std::size_t ReadCacheHeaders(char *data, std::size_t size, std::size_t count, void *context) {
    auto &response = *static_cast<HttpReply *>(context);
    if (size && count > 8192 / size)
        return 0;
    const std::string_view line(data, size * count);
    const auto colon = line.find(':');
    std::string key(line.substr(0, colon));
    std::ranges::transform(key, key.begin(), [](char ch) {
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    });
    if (colon != line.npos && (key == "cache-control" || key == "age")) {
        auto value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        auto &field = key == "age" ? response.age : response.cache_control;
        if (field.size() + value.size() >= 1024)
            return 0;
        if (!field.empty())
            field += ',';
        field += value;
    }
    return line.size();
}

HttpReply Perform(const std::string &url, const std::string *request, curl_slist *headers,
                  long timeout_seconds) {
    HttpReply response;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl ||
        curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_SSL_SESSIONID_CACHE, 0L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout_seconds) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, ReadResponse) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response.body) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, ReadCacheHeaders) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &response) != CURLE_OK)
        return {};
    if (request &&
        (curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, request->data()) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(request->size())) != CURLE_OK))
        return {};

    const auto result = curl_easy_perform(curl.get());
    response.curl_code = result;
    if (result == CURLE_COULDNT_RESOLVE_HOST || result == CURLE_COULDNT_CONNECT ||
        result == CURLE_PEER_FAILED_VERIFICATION || result == CURLE_SSL_CONNECT_ERROR)
        return response;
    if (result != CURLE_OK ||
        curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &response.status) != CURLE_OK) {
        response.transport = Status::OutcomeUnknown;
        return response;
    }
    response.transport = Status::Ok;
    return response;
}

HttpReply RequestGcp(std::string_view resource, std::string_view action, const std::string &request,
                     long timeout_seconds) {
    std::string authorization;
    if (!GetAuthorization(authorization))
        return {};

    auto *list = curl_slist_append(nullptr, authorization.c_str());
    for (volatile char &byte : authorization)
        byte = 0;
    if (!list)
        return {};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(list, &curl_slist_free_all);
    if (!curl_slist_append(list, "Content-Type: application/json"))
        return {};
    return Perform(ResourceUrl(resource, action), &request, headers.get(), timeout_seconds);
}

Status RequestStatus(const HttpReply &reply) {
    if (reply.transport != Status::Ok)
        return reply.transport;
    switch (reply.status) {
    case 200: return Status::Ok;
    case 400: return Status::InvalidArgument;
    case 401:
    case 403: return Status::AccessDenied;
    case 404: return Status::NotFound;
    default: return Status::OutcomeUnknown;
    }
}

bool DecodeBase64(std::string_view input, std::string &output) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (input.size() % 4 || input.size() > ((MaxPayloadBytes + 2) / 3) * 4)
        return false;
    for (std::size_t i = 0; i < input.size(); i += 4) {
        const auto a = alphabet.find(input[i]);
        const auto b = alphabet.find(input[i + 1]);
        const bool pad_c = input[i + 2] == '=';
        const bool pad_d = input[i + 3] == '=';
        const auto c = pad_c ? 0 : alphabet.find(input[i + 2]);
        const auto d = pad_d ? 0 : alphabet.find(input[i + 3]);
        if (a == alphabet.npos || b == alphabet.npos || c == alphabet.npos || d == alphabet.npos ||
            ((pad_c || pad_d) && i + 4 != input.size()) ||
            (pad_c && (!pad_d || (b & 15))) || (pad_d && !pad_c && (c & 3)))
            return false;
        output.push_back(static_cast<char>((a << 2) | (b >> 4)));
        if (!pad_c)
            output.push_back(static_cast<char>((b << 4) | (c >> 2)));
        if (!pad_d)
            output.push_back(static_cast<char>((c << 6) | d));
    }
    return output.size() <= MaxPayloadBytes;
}

bool HasUniqueFields(const rapidjson::Value &object) {
    std::set<std::string_view> names;
    for (const auto &member : object.GetObject()) {
        const std::string_view name(member.name.GetString(), member.name.GetStringLength());
        if (name.contains('\0') || !names.insert(name).second)
            return false;
    }
    return true;
}

std::string_view Field(const rapidjson::Value &object, const char *name) {
    const auto field = object.FindMember(name);
    if (field == object.MemberEnd() || !field->value.IsString())
        return {};
    return {field->value.GetString(), field->value.GetStringLength()};
}

bool ReadMessage(const rapidjson::Value &value, Delivery &delivery) {
    if (!value.IsObject() || !HasUniqueFields(value))
        return false;
    const auto id = Field(value, "messageId");
    if (id.empty() || id.size() > MaxMessageIdBytes || id.contains('\0'))
        return false;
    delivery.message_id = id;
    const auto data = value.FindMember("data");
    if (data != value.MemberEnd() &&
        (!data->value.IsString() || !DecodeBase64(Field(value, "data"), delivery.payload)))
        return false;
    const auto attrs = value.FindMember("attributes");
    if (attrs != value.MemberEnd()) {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer writer(buffer);
        if (!attrs->value.Accept(writer))
            return false;
        const std::string_view encoded(buffer.GetString(), buffer.GetSize());
        if (!ValidAttributes(encoded))
            return false;
        delivery.attributes = encoded;
    }
    return !delivery.payload.empty() || !delivery.attributes.empty();
}

} // namespace

PublishResult PublishGcp(std::string_view topic, std::string_view payload, std::string_view attributes_json) {
    const auto reply = RequestGcp(topic, ":publish", BuildBody(payload, attributes_json), 15);
    if (reply.transport != Status::Ok)
        return {reply.transport, {}};
    return ParseResponse(reply.status, reply.body);
}

Status PullGcp(std::string_view subscription, Delivery &out) {
    const auto reply = RequestGcp(subscription, ":pull", R"({"maxMessages":1})", 2);
    if (const auto status = RequestStatus(reply); status != Status::Ok)
        return status;

    rapidjson::Document json;
    json.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
        reply.body.data(), reply.body.size());
    if (json.HasParseError() || !json.IsObject() || !HasUniqueFields(json))
        return Status::Unavailable;

    const auto messages = json.FindMember("receivedMessages");
    if (messages == json.MemberEnd() || (messages->value.IsArray() && messages->value.Empty()))
        return Status::Pending;
    if (!messages->value.IsArray() || messages->value.Size() != 1 || !messages->value[0].IsObject())
        return Status::Unavailable;
    const auto &entry = messages->value[0];
    if (!HasUniqueFields(entry))
        return Status::Unavailable;
    const auto ack_id = Field(entry, "ackId");
    if (ack_id.empty() || ack_id.size() > 4096 || ack_id.contains('\0') || !entry.HasMember("message"))
        return Status::Unavailable;

    Delivery delivery;
    delivery.ack_id = ack_id;
    if (!ReadMessage(entry["message"], delivery))
        return Status::InvalidArgument;
    out = std::move(delivery);
    return Status::Ok;
}

bool ReadPushMessage(std::string_view body, std::string_view subscription, Delivery &out) {
    if (body.empty() || body.size() > MaxResponseBytes || body.contains('\0'))
        return false;
    rapidjson::Document document;
    document.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(body.data(), body.size());
    if (document.HasParseError() || !document.IsObject() || !HasUniqueFields(document) ||
        Field(document, "subscription") != subscription || !document.HasMember("message"))
        return false;
    return ReadMessage(document["message"], out);
}

bool FetchGoogleKeys(std::string &json, std::string &cache_control, std::string &age) {
    auto reply = Perform("https://www.googleapis.com/oauth2/v3/certs", nullptr, nullptr, 5);
    if (reply.transport != Status::Ok || reply.status != 200) {
        char message[112];
        const auto bytes = std::snprintf(message, sizeof(message),
            "[messaging] signing-key fetch failed (HTTPS transport %d, HTTP %ld)\n",
            static_cast<int>(reply.curl_code), reply.status);
        if (bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(message))
            svcOutputDebugString(message, bytes);
        return false;
    }
    json = std::move(reply.body);
    cache_control = std::move(reply.cache_control);
    age = std::move(reply.age);
    return true;
}

Status SettleGcp(std::string_view subscription, std::string_view receipt, Settlement settlement) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer writer(buffer);
    writer.StartObject();
    writer.Key("ackIds");
    writer.StartArray();
    writer.String(receipt.data(), receipt.size());
    writer.EndArray();
    if (settlement != Settlement::Ack) {
        writer.Key("ackDeadlineSeconds");
        writer.Uint(settlement == Settlement::Extend ? 15 : 0);
    }
    writer.EndObject();
    const auto action = settlement == Settlement::Ack ? ":acknowledge" : ":modifyAckDeadline";
    return RequestStatus(RequestGcp(subscription, action, {buffer.GetString(), buffer.GetSize()}, 2));
}

} // namespace messaging
