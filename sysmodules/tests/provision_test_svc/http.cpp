#include "http.hpp"

#include <algorithm>
#include <string_view>
#include <switch.h>

// Only the test service uses this clock for request signing.
extern "C" Result __wrap_timeGetCurrentTime(TimeType, u64 *out) {
    *out = 1767225600;
    return 0;
}

namespace bucket {
namespace {
constexpr std::string_view Account = "123456789012";
constexpr std::string_view Host = "https://sqs.eu-west-2.amazonaws.com/";
constexpr std::string_view First = "hz-01000000000000000000000000000000";
constexpr std::string_view Existing = "hz-02000000000000000000000000000000";
constexpr std::string_view Uncertain = "hz-03000000000000000000000000000000";
bool created = false;
bool uncertain_created = false;

std::string Url(std::string_view name) {
    return std::string(Host) + std::string(Account) + '/' + std::string(name);
}

bool HasTarget(const HttpRequest &request, std::string_view target) {
    return std::ranges::find(request.headers, "x-amz-target: AmazonSQS." + std::string(target)) !=
           request.headers.end();
}
}

bool HttpPerform(const HttpRequest &request, HttpResponse &response) {
    response = {};
    if (request.method != "POST")
        return false;
    if (request.url == "https://sts.eu-west-2.amazonaws.com/" &&
        request.body == "Action=GetCallerIdentity&Version=2011-06-15") {
        response = {200, "<Account>" + std::string(Account) + "</Account>"};
        return true;
    }
    if (request.url != Host)
        return false;

    const bool lookup = HasTarget(request, "GetQueueUrl");
    for (const auto name : {First, Existing, Uncertain}) {
        if (request.body != "{\"QueueName\":\"" + std::string(name) + "\"}")
            continue;
        const bool present = name == Existing || (name == First && created) ||
                             (name == Uncertain && uncertain_created);
        if (lookup) {
            response = present
                ? HttpResponse{200, "{\"QueueUrl\":\"" + Url(name) + "\"}"}
                : HttpResponse{400, "{\"__type\":\"com.amazonaws.sqs#QueueDoesNotExist\"}"};
            return true;
        }
        if (!HasTarget(request, "CreateQueue") || present)
            return false;
        if (name == Uncertain) {
            uncertain_created = true;
            return false;
        }
        created = true;
        response = {200, "{\"QueueUrl\":\"" + Url(name) + "\"}"};
        return true;
    }

    if (HasTarget(request, "DeleteQueue") && request.body == "{\"QueueUrl\":\"" + Url(First) + "\"}" && created) {
        created = false;
        response.status = 200;
        return true;
    }
    return false;
}
}
