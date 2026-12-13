#include "provider.hpp"
#include "provider_auth.hpp"

#include <cloud_metadata/client.hpp>
#include <kumo/cloud/aws_query_signing.hpp>
#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/pubsub_resource.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

namespace kumo::provision {
namespace detail {
using namespace kumo::cloud;

template <size_t Size>
std::string_view Field(const char (&value)[Size]) {
    const auto length = strnlen(value, Size);
    if (length == Size || std::any_of(value + length, value + Size, [](char c) { return c != 0; }))
        return {};
    return {value, length};
}

bool Digits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

template <size_t Size>
void Copy(char (&dest)[Size], std::string_view text) {
    std::memcpy(dest, text.data(), text.size());
}

template <size_t Size>
size_t Metadata(std::array<char, Size> &buffer, bool aws) {
    const auto name = smEncodeName(cloud_metadata::AuthServiceName);
    constexpr u32 AtmosphereHasService = 65100;
    u8 present = 0;
    if (R_FAILED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService, name, present)) || !present)
        return 0;
    Service service{};
    if (R_FAILED(cloud_metadata::client::ConnectAuth(service)))
        return 0;
    cloud_metadata::Output output{};
    const auto rc = aws
        ? cloud_metadata::client::GetAwsCredentials(service, buffer.data(), buffer.size(), output)
        : cloud_metadata::client::GetGcpAccessToken(service, buffer.data(), buffer.size(), output);
    serviceClose(&service);
    return R_SUCCEEDED(rc) && !output.status && output.extra && output.bytes_written <= buffer.size()
        ? output.bytes_written : 0;
}

bool AwsIdentity(const Config &config, AwsCredentials &credentials) {
    if (!config.aws.access_key_id.empty()) {
        credentials = config.aws;
        return true;
    }
    std::array<char, 16384> buffer{};
    const auto size = Metadata(buffer, true);
    rapidjson::Document doc;
    if (size)
        doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(buffer.data(), size);
    for (volatile char &byte : buffer)
        byte = 0;
    if (!size || doc.HasParseError() ||
        !HasFields(doc, {"AccessKeyId", "SecretAccessKey", "Token"}, {"Code", "LastUpdated", "Type", "Expiration"}))
        return false;
    credentials = {std::string(AsString(doc["AccessKeyId"])), std::string(AsString(doc["SecretAccessKey"])),
                   std::string(AsString(doc["Token"]))};
    return !credentials.session_token.empty() && ValidAwsCredentials(credentials);
}

bool PrepareAwsPost(bucket::HttpRequest &request, const AwsCredentials &credentials,
                    const std::string &host, const std::string &region, std::string_view service,
                    std::string_view content_type, std::string_view target, std::string body) {
    request = {.url = "https://" + host + "/", .method = "POST",
               .body = std::move(body), .max_response = 16384};
    char stamp[32]{};
    std::string authorization;
    auto signing = credentials;
    const bool signed_ok = SignRegionalAwsPost(signing, host, region, service, content_type, target,
                                                request.body, stamp, authorization);
    EraseSecret(signing.secret_access_key);
    EraseSecret(signing.session_token);
    if (!signed_ok)
        return false;
    request.headers = {"Content-Type: " + std::string(content_type), std::string("x-amz-date: ") + stamp,
                       "Authorization: " + authorization};
    if (!target.empty())
        request.headers.push_back("x-amz-target: " + std::string(target));
    if (!credentials.session_token.empty())
        request.headers.push_back("x-amz-security-token: " + credentials.session_token);
    return true;
}

std::string AwsAccount(const AwsCredentials &credentials, const std::string &region, const std::string &suffix) {
    bucket::HttpRequest request;
    if (!PrepareAwsPost(request, credentials, "sts." + region + suffix, region, "sts",
                        "application/x-www-form-urlencoded", {}, "Action=GetCallerIdentity&Version=2011-06-15"))
        return {};
    bucket::HttpResponse reply;
    const bool received = bucket::HttpPerform(request, reply);
    for (auto &header : request.headers)
        EraseSecret(header);
    if (!received || reply.status != 200)
        return {};
    const auto start = reply.body.find("<Account>");
    if (start == std::string::npos)
        return {};
    const std::string_view account = std::string_view(reply.body).substr(start + 9);
    if (account.size() < 22 || account.substr(12, 10) != "</Account>" || !Digits(account.substr(0, 12)))
        return {};
    return std::string(account.substr(0, 12));
}

bool SignS3(bucket::HttpRequest &request, const AwsCredentials &credentials, const std::string &host,
            const std::string &region, std::string_view expected_owner = {}) {
    u64 wall = 0;
    char stamp[32]{};
    tm utc{};
    std::string auth;
    bool signed_ok = false;
    if (R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) &&
        wall >= 1577836800 && wall <= INT64_MAX) {
        const time_t now = wall;
        if (gmtime_r(&now, &utc) && std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc)) {
            unsigned char digest[32];
            sha256CalculateHash(digest, request.body.data(), request.body.size());
            std::string hash;
            constexpr char hex[] = "0123456789abcdef";
            for (auto byte : digest) {
                hash += hex[byte >> 4];
                hash += hex[byte & 15];
            }
            auto headers = "host:" + host + "\nx-amz-content-sha256:" + hash + "\nx-amz-date:" + stamp + "\n";
            std::string names = "host;x-amz-content-sha256;x-amz-date";
            request.headers.push_back("x-amz-content-sha256: " + hash);
            request.headers.push_back(std::string("x-amz-date: ") + stamp);
            if (!expected_owner.empty()) {
                headers += "x-amz-expected-bucket-owner:" + std::string(expected_owner) + "\n";
                names += ";x-amz-expected-bucket-owner";
                request.headers.push_back("x-amz-expected-bucket-owner: " + std::string(expected_owner));
            }
            if (!credentials.session_token.empty()) {
                headers += "x-amz-security-token:" + credentials.session_token + "\n";
                names += ";x-amz-security-token";
                request.headers.push_back("x-amz-security-token: " + credentials.session_token);
            }
            const auto canonical = request.method + "\n/\n\n" + headers + "\n" + names + "\n" + hash;
            signed_ok = cloud_metadata::client::SignAwsV4(credentials.access_key_id, credentials.secret_access_key,
                                                          stamp, region, "s3", canonical, names, auth);
        }
    }
    if (!signed_ok)
        return false;
    request.headers.push_back("Authorization: " + auth);
    return true;
}

bool PrepareAws(const ProvisionBucketSpec &spec, BucketCreate &create, const Config &config) {
    AwsCredentials credentials;
    if (!AwsIdentity(config, credentials))
        return false;
    const std::string region(spec.location);
    const std::string suffix = region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com";
    const auto account = AwsAccount(credentials, region, suffix);
    auto &request = create.request;
    const auto host = std::string(spec.name) + ".s3." + region + suffix;
    request.url = "https://" + host + "/";
    request.method = "PUT";
    request.body = "<CreateBucketConfiguration xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">"
                   "<LocationConstraint>" + region + "</LocationConstraint></CreateBucketConfiguration>";
    request.headers = {"Content-Type: application/xml"};
    request.max_response = 16384;

    const bool ready = !account.empty() && SignS3(request, credentials, host, region);
    EraseSecret(credentials.secret_access_key);
    EraseSecret(credentials.session_token);
    if (ready)
        Copy(create.reference.account, account);
    return ready;
}

bool ExchangeGoogleToken(const std::string &form, std::string &out) {
    bucket::HttpRequest request{.url = GoogleTokenUrl, .method = "POST", .body = form,
                                .headers = {"Content-Type: application/x-www-form-urlencoded"},
                                .max_response = 16384};
    bucket::HttpResponse reply;
    const bool success = bucket::HttpPerform(request, reply) && reply.status == 200;
    EraseSecret(request.body);
    if (success)
        out = std::move(reply.body);
    return success;
}

bool GoogleIdentity(const Config &config, std::string &token) {
    if (config.google) {
        const std::scoped_lock lock(config.google_mutex);
        u64 wall = 0;
        const auto elapsed = armTicksToNs(armGetSystemTick()) / 1'000'000'000;
        return R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) &&
               wall >= 1577836800 && wall <= INT64_MAX &&
               config.google->Get(wall, elapsed, ExchangeGoogleToken, token);
    }
    std::array<char, 8192> buffer{};
    const auto size = Metadata(buffer, false);
    token.assign(buffer.data(), size);
    for (volatile char &byte : buffer)
        byte = 0;
    return size != 0;
}

bool PrepareGoogleRequest(bucket::HttpRequest &request, const Config &config) {
    std::string token;
    const bool valid = GoogleIdentity(config, token) && !token.empty() &&
                       std::ranges::all_of(token, [](char c) { return c >= '!' && c <= '~'; });
    if (valid) {
        request.headers = {"Content-Type: application/json", "Authorization: Bearer " + token};
        request.max_response = 16384;
    }
    EraseSecret(token);
    return valid;
}

bool PrepareGcp(const ProvisionBucketSpec &spec, BucketCreate &create, const Config &config) {
    auto &request = create.request;
    if (!PrepareGoogleRequest(request, config))
        return false;
    request.url = "https://storage.googleapis.com/storage/v1/b?project=" + std::string(spec.project);
    request.method = "POST";
    request.body = "{\"name\":\"" + std::string(spec.name) + "\",\"location\":\"" + create.reference.location +
                   "\",\"iamConfiguration\":{\"uniformBucketLevelAccess\":{\"enabled\":true},"
                   "\"publicAccessPrevention\":\"enforced\"}}";
    Copy(create.reference.account, spec.project);
    return true;
}
}

using namespace detail;
using namespace kumo::cloud;

BucketCreate::~BucketCreate() {
    for (auto &header : request.headers)
        EraseSecret(header);
}

bool ValidSpec(const ProvisionBucketSpec &spec) {
    const auto name = Field(spec.name);
    const auto location = Field(spec.location);
    const auto project = Field(spec.project);
    const auto location_char = [&](char c) {
        return AsciiLowerOrDigit(c) || (spec.provider == ProvisionGcp && c >= 'A' && c <= 'Z');
    };
    if (name.size() < 3 || !AsciiLowerOrDigit(name.front()) || !AsciiLowerOrDigit(name.back()) ||
        !std::ranges::all_of(name, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; }) ||
        location.empty() || !location_char(location.front()) || !location_char(location.back()) ||
        !std::ranges::all_of(location, [&](char c) { return location_char(c) || c == '-'; }))
        return false;
    if (spec.provider == ProvisionAws)
        // The legacy us-east-1 behavior can reset the ACL of an existing bucket.
        return std::ranges::all_of(spec.project, [](char c) { return c == 0; }) &&
               location != "us-east-1" && location.find('-') != location.npos;
    return spec.provider == ProvisionGcp && Digits(project) && project.size() <= 20 && project.front() != '0';
}

bool Prepare(const ProvisionBucketSpec &spec, BucketCreate &create, const Config &config,
             const ProvisionRequestId &) {
    create.reference.provider = spec.provider;
    Copy(create.reference.name, spec.name);
    Copy(create.reference.location, spec.location);
    if (spec.provider == ProvisionAws)
        return PrepareAws(spec, create, config);
    for (char &c : create.reference.location)
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
    return PrepareGcp(spec, create, config);
}

ProvisionBucketResult Execute(const BucketCreate &create) {
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(create.request, reply))
        return {.status = ProvisionOutcomeUnknown};
    const auto status = static_cast<u32>(reply.status);
    if (status == 200 || (status == 201 && create.reference.provider == ProvisionGcp))
        return {ProvisionCreated, status, create.reference};
    if (status == 409)
        return {.status = ProvisionConflict, .http_status = status};
    if (status >= 400 && status < 500 && status != 408)
        return {.status = ProvisionRejected, .http_status = status};
    return {.status = ProvisionOutcomeUnknown, .http_status = status};
}

std::string RequestIdHex(const ProvisionRequestId &id) {
    std::string name;
    name.reserve(32);
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : id.bytes) {
        name += hex[byte >> 4];
        name += hex[byte & 15];
    }
    return name;
}

SqsQueueCreate::~SqsQueueCreate() {
    for (auto *req : {&lookup, &request})
        for (auto &header : req->headers)
            EraseSecret(header);
}

bool ValidSpec(const ProvisionSqsQueueSpec &spec) {
    const auto region = Field(spec.region);
    return region.size() >= 5 && AsciiLowerOrDigit(region.front()) && AsciiLowerOrDigit(region.back()) &&
           region.contains('-') &&
           std::ranges::all_of(region, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; });
}

bool Prepare(const ProvisionSqsQueueSpec &spec, SqsQueueCreate &create, const Config &config,
             const ProvisionRequestId &id) {
    AwsCredentials credentials;
    const std::string region(spec.region);
    const std::string suffix = region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com";
    const auto host = "sqs." + region + suffix;
    const auto body = "{\"QueueName\":\"hz-" + RequestIdHex(id) + "\"}";
    constexpr std::string_view json = "application/x-amz-json-1.0";
    bool ready = false;
    if (AwsIdentity(config, credentials)) {
        const auto account = AwsAccount(credentials, region, suffix);
        if (!account.empty()) {
            Copy(create.reference.account, account);
            Copy(create.reference.region, region);
            Copy(create.reference.url, "https://" + host + '/' + account + "/hz-" + RequestIdHex(id));
            ready = PrepareAwsPost(create.lookup, credentials, host, region, "sqs", json,
                                   "AmazonSQS.GetQueueUrl", body) &&
                    PrepareAwsPost(create.request, credentials, host, region, "sqs", json,
                                   "AmazonSQS.CreateQueue", body);
        }
    }
    EraseSecret(credentials.secret_access_key);
    EraseSecret(credentials.session_token);
    return ready;
}

namespace {
std::string_view ResponseField(const bucket::HttpResponse &reply, const char *key, rapidjson::Document &doc) {
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
        reply.body.data(), reply.body.size());
    if (doc.HasParseError() || !doc.IsObject())
        return {};
    const auto member = doc.FindMember(key);
    return member == doc.MemberEnd() ? std::string_view{} : AsString(member->value);
}

std::string_view SqsError(const bucket::HttpResponse &reply, rapidjson::Document &doc) {
    auto type = ResponseField(reply, "__type", doc);
    const auto prefix = type.rfind('#');
    if (prefix != type.npos)
        type.remove_prefix(prefix + 1);
    return type;
}
}

ProvisionSqsQueueResult Execute(const SqsQueueCreate &create) {
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(create.lookup, reply))
        return {.status = ProvisionRejected};

    auto status = static_cast<u32>(reply.status);
    if (status == 200)
        return {.status = ProvisionConflict, .http_status = status};

    rapidjson::Document lookup;
    const auto error = SqsError(reply, lookup);
    if (status != 400 || (error != "QueueDoesNotExist" && error != "AWS.SimpleQueueService.NonExistentQueue"))
        return {.status = ProvisionRejected, .http_status = status};

    if (!bucket::HttpPerform(create.request, reply))
        return {.status = ProvisionOutcomeUnknown};
    status = static_cast<u32>(reply.status);
    rapidjson::Document response;
    if (status == 200) {
        if (ResponseField(reply, "QueueUrl", response) != create.reference.url)
            return {.status = ProvisionOutcomeUnknown, .http_status = status};
        // SQS documents a one-second delay before a newly created queue can be used.
        svcSleepThread(1'000'000'000);
        return {ProvisionCreated, status, create.reference};
    }
    if (status == 409 || SqsError(reply, response) == "QueueNameExists")
        return {.status = ProvisionConflict, .http_status = status};
    if (status >= 400 && status < 500 && status != 408)
        return {.status = ProvisionRejected, .http_status = status};
    return {.status = ProvisionOutcomeUnknown, .http_status = status};
}

PubSubCreate::~PubSubCreate() {
    for (auto &header : request.headers)
        EraseSecret(header);
}

bool ValidSpec(const ProvisionPubSubTopicSpec &spec) {
    return ValidPubSubResource(Field(spec.name), "topics/");
}

bool ValidSpec(const ProvisionPubSubPullSubscriptionSpec &spec) {
    return ValidPubSubResource(Field(spec.name), "subscriptions/") &&
           ValidPubSubResource(Field(spec.topic), "topics/");
}

namespace {
bool PreparePubSub(std::string_view name, std::string body, PubSubCreate &create, const Config &config) {
    if (!PrepareGoogleRequest(create.request, config))
        return false;
    Copy(create.reference.name, name);
    create.request.url = PubSubResourceUrl(name, {});
    create.request.method = "PUT";
    create.request.body = std::move(body);
    return true;
}
}

bool Prepare(const ProvisionPubSubTopicSpec &spec, PubSubCreate &create, const Config &config,
             const ProvisionRequestId &) {
    return PreparePubSub(spec.name, "{}", create, config);
}

bool Prepare(const ProvisionPubSubPullSubscriptionSpec &spec, PubSubCreate &create, const Config &config,
             const ProvisionRequestId &) {
    // Resource validation excludes characters that need JSON string escaping.
    return PreparePubSub(spec.name, "{\"topic\":\"" + std::string(spec.topic) +
                        "\",\"expirationPolicy\":{}}", create, config);
}

ProvisionPubSubResult Execute(const PubSubCreate &create) {
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(create.request, reply))
        return {.status = ProvisionOutcomeUnknown};
    const auto status = static_cast<u32>(reply.status);
    if (status == 200 || status == 201)
        return {ProvisionCreated, status, create.reference};
    if (status == 409)
        return {.status = ProvisionConflict, .http_status = status};
    if (status >= 400 && status < 500 && status != 408)
        return {.status = ProvisionRejected, .http_status = status};
    return {.status = ProvisionOutcomeUnknown, .http_status = status};
}

Destroy::~Destroy() {
    for (auto *req : {&lookup, &request})
        for (auto &header : req->headers)
            EraseSecret(header);
}

namespace {
bool EmptyField(const auto &field) {
    return std::ranges::all_of(field, [](char c) { return c == 0; });
}

bool ValidDestroyName(std::string_view name, std::string_view extra) {
    return name.size() >= 3 && name.size() <= 63 &&
           AsciiLowerOrDigit(name.front()) && AsciiLowerOrDigit(name.back()) &&
           std::ranges::all_of(name, [&](char c) { return AsciiLowerOrDigit(c) || extra.contains(c); });
}

bool ValidRegion(std::string_view region) {
    return region.size() >= 5 && AsciiLowerOrDigit(region.front()) && AsciiLowerOrDigit(region.back()) &&
           region.contains('-') &&
           std::ranges::all_of(region, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; });
}

std::string AwsSuffix(std::string_view region) {
    return region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com";
}

std::string SqsHost(const std::string &region) {
    return "sqs." + region + AwsSuffix(region);
}

bool ValidSqsDestroy(std::string_view url, std::string_view region, std::string_view account) {
    if (!ValidRegion(region) || account.size() != 12 || !Digits(account))
        return false;
    const auto prefix = "https://" + SqsHost(std::string(region)) + '/' + std::string(account) + '/';
    if (!url.starts_with(prefix))
        return false;
    url.remove_prefix(prefix.size());
    return !url.empty() && url.size() <= 80 && std::ranges::all_of(url, [](char c) {
        return AsciiLowerOrDigit(c) || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

bool PrepareAwsDestroy(const ProvisionDestroySpec &spec, Destroy &destroy, const Config &config) {
    AwsCredentials credentials;
    bool ready = false;
    if (AwsIdentity(config, credentials)) {
        const std::string region(spec.location);
        if (spec.kind == ProvisionS3Bucket) {
            const auto host = std::string(spec.name) + ".s3." + region + AwsSuffix(region);
            destroy.request = {.url = "https://" + host + "/", .method = "DELETE", .max_response = 16384};
            ready = SignS3(destroy.request, credentials, host, region, spec.account);
        } else if (AwsAccount(credentials, region, AwsSuffix(region)) == spec.account) {
            auto name = std::string_view(spec.name);
            name.remove_prefix(name.rfind('/') + 1);
            constexpr std::string_view json = "application/x-amz-json-1.0";
            const auto host = SqsHost(region);
            ready = PrepareAwsPost(destroy.request, credentials, host, region, "sqs", json,
                                   "AmazonSQS.DeleteQueue", "{\"QueueUrl\":\"" + std::string(spec.name) + "\"}") &&
                    PrepareAwsPost(destroy.lookup, credentials, host, region, "sqs", json,
                                   "AmazonSQS.GetQueueUrl", "{\"QueueName\":\"" + std::string(name) + "\"}");
            destroy.lookup.timeout_seconds = 8;
        }
    }
    EraseSecret(credentials.secret_access_key);
    EraseSecret(credentials.session_token);
    return ready;
}

bool NotFoundSqs(const bucket::HttpResponse &reply) {
    rapidjson::Document doc;
    const auto type = SqsError(reply, doc);
    return reply.status == 400 && (type == "QueueDoesNotExist" || type == "AWS.SimpleQueueService.NonExistentQueue");
}

ProvisionDestroyResult Destroyed(const Destroy &op, long status) {
    return {ProvisionDestroyed, static_cast<u32>(status), op.reference};
}

ProvisionDestroyResult DeleteFailure(long status) {
    if (status == 409 || status == 412)
        return {.status = ProvisionConflict, .http_status = static_cast<u32>(status)};
    const bool rejected = status >= 400 && status < 500 && status != 408;
    return {.status = rejected ? ProvisionRejected : ProvisionOutcomeUnknown,
            .http_status = static_cast<u32>(status)};
}

ProvisionDestroyResult ExecuteSqsDestroy(const Destroy &op) {
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(op.lookup, reply))
        return {.status = ProvisionRejected};
    if (NotFoundSqs(reply))
        return Destroyed(op, reply.status);
    rapidjson::Document found;
    if (reply.status != 200 || ResponseField(reply, "QueueUrl", found) != op.reference.name)
        return {.status = ProvisionRejected, .http_status = static_cast<u32>(reply.status)};

    if (!bucket::HttpPerform(op.request, reply))
        return {.status = ProvisionOutcomeUnknown};
    if (NotFoundSqs(reply))
        return Destroyed(op, reply.status);
    if (reply.status != 200)
        return DeleteFailure(reply.status);

    const auto start = armTicksToNs(armGetSystemTick());
    constexpr u64 Second = 1'000'000'000;
    do {
        svcSleepThread(2 * Second);
        if (bucket::HttpPerform(op.lookup, reply)) {
            if (NotFoundSqs(reply))
                return Destroyed(op, 200);
            if (reply.status == 401 || reply.status == 403)
                break;
        }
    } while (armTicksToNs(armGetSystemTick()) - start < 60 * Second);
    return {.status = ProvisionOutcomeUnknown, .http_status = 200};
}

ProvisionDestroyResult ExecuteGcsDestroy(const Destroy &op) {
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(op.lookup, reply))
        return {.status = ProvisionRejected};
    if (reply.status == 404)
        return Destroyed(op, reply.status);
    if (reply.status != 200)
        return {.status = ProvisionRejected, .http_status = static_cast<u32>(reply.status)};
    rapidjson::Document metadata;
    const auto generation = ResponseField(reply, "metageneration", metadata);
    if (!HasFields(metadata, {"name", "projectNumber", "location", "metageneration"}) ||
        !Digits(generation))
        return {.status = ProvisionRejected, .http_status = 200};
    if (AsString(metadata["name"]) != op.reference.name ||
        AsString(metadata["projectNumber"]) != op.reference.account ||
        AsString(metadata["location"]) != op.reference.location)
        return {.status = ProvisionConflict, .http_status = 200};

    auto request = op.request;
    request.url += "?ifMetagenerationMatch=" + std::string(generation);
    const bool received = bucket::HttpPerform(request, reply);
    for (auto &header : request.headers)
        EraseSecret(header);
    if (!received)
        return {.status = ProvisionOutcomeUnknown};
    if (reply.status == 204 || reply.status == 404)
        return Destroyed(op, reply.status);
    return DeleteFailure(reply.status);
}
}

bool ValidSpec(const ProvisionDestroySpec &spec) {
    const auto name = Field(spec.name);
    const auto region = Field(spec.location);
    const auto account = Field(spec.account);
    switch (spec.kind) {
        case ProvisionS3Bucket:
            return ValidDestroyName(name, "-") && ValidRegion(region) && account.size() == 12 && Digits(account);
        case ProvisionGcsBucket:
            return ValidDestroyName(name, "-_.") && Digits(account) && !region.empty() &&
                   std::ranges::all_of(region, [](char c) {
                       return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
                   });
        case ProvisionSqsQueue:
            return ValidSqsDestroy(name, region, account);
        case ProvisionPubSubTopic:
        case ProvisionPubSubSubscription:
            return EmptyField(spec.location) && EmptyField(spec.account) &&
                   ValidPubSubResource(name, spec.kind == ProvisionPubSubTopic ? "topics/" : "subscriptions/");
        default:
            return false;
    }
}

bool Prepare(const ProvisionDestroySpec &spec, Destroy &destroy, const Config &config,
             const ProvisionRequestId &) {
    destroy.reference = spec;
    if (spec.kind == ProvisionS3Bucket || spec.kind == ProvisionSqsQueue)
        return PrepareAwsDestroy(spec, destroy, config);
    if (!PrepareGoogleRequest(destroy.request, config))
        return false;
    destroy.request.method = "DELETE";
    if (spec.kind == ProvisionGcsBucket) {
        destroy.request.url = "https://storage.googleapis.com/storage/v1/b/" + std::string(spec.name);
        destroy.lookup = destroy.request;
        destroy.lookup.method = "GET";
        destroy.lookup.url += "?fields=name,projectNumber,location,metageneration";
    } else {
        destroy.request.url = PubSubResourceUrl(spec.name, {});
    }
    return true;
}

ProvisionDestroyResult Execute(const Destroy &op) {
    if (op.reference.kind == ProvisionSqsQueue)
        return ExecuteSqsDestroy(op);
    if (op.reference.kind == ProvisionGcsBucket)
        return ExecuteGcsDestroy(op);
    bucket::HttpResponse reply;
    if (!bucket::HttpPerform(op.request, reply))
        return {.status = ProvisionOutcomeUnknown};
    const bool s3 = op.reference.kind == ProvisionS3Bucket;
    if ((!s3 && (reply.status == 200 || reply.status == 204 || reply.status == 404)) ||
        (s3 && (reply.status == 204 ||
                (reply.status == 404 && reply.body.contains("<Code>NoSuchBucket</Code>")))))
        return Destroyed(op, reply.status);
    return DeleteFailure(reply.status);
}

}
