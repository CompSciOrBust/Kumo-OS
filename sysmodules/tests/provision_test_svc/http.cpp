#include "http.hpp"

#include <algorithm>
#include <cstdio>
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
constexpr std::string_view InstanceId = "i-12345678901234567";
constexpr std::string_view Ec2Token = "06000000000000000000000000000000";
bool ec2_created = false, ec2_terminated = false;

bool CallEc2(const HttpRequest &request, HttpResponse &response) {
    auto body = std::string_view(request.body);
    const std::string version = "Version=2016-11-15&Action=";
    if (request.method != "POST" || !body.starts_with(version))
        return false;
    body.remove_prefix(version.size());
    const std::string instance = "InstanceId.1=" + std::string(InstanceId);
    if (body == "RunInstances&MinCount=1&MaxCount=1&ClientToken=" + std::string(Ec2Token) +
                "&LaunchTemplate.LaunchTemplateId=lt-12345678901234567&LaunchTemplate.Version=7" &&
        !ec2_created) {
        ec2_created = true;
        return false; // Simulate a lost response after the provider accepted the launch.
    }
    if (body == "TerminateInstances&" + instance && ec2_created && !ec2_terminated) {
        ec2_terminated = true;
        response.status = 200;
        return true;
    }
    if (ec2_created && (body == "DescribeInstances&" + instance ||
        body == "DescribeInstances&Filter.1.Name=client-token&Filter.1.Value.1=" + std::string(Ec2Token))) {
        response = {200, "<instanceId>" + std::string(InstanceId) + "</instanceId><instanceState><name>" +
                         (ec2_terminated ? "terminated" : "running") + "</name></instanceState>"};
        return true;
    }
    return false;
}

constexpr std::string_view GceBase = "https://compute.googleapis.com/compute/v1/projects/example-project/zones/europe-west2-a";
constexpr std::string_view GceToken = "08000000000000000000000000000000";
const std::string GceName = "hz-" + std::string(GceToken);
const std::string GceCollection = std::string(GceBase) + "/instances";
const std::string GceInstance = GceCollection + '/' + GceName;
bool gce_created = false, gce_terminated = false;

bool RecoveryEnabled() {
    auto *file = std::fopen("system:/vm-recovery-enabled", "rb");
    if (!file)
        return false;
    std::fclose(file);
    return true;
}

bool CallGce(const HttpRequest &request, HttpResponse &response) {
    if (request.url == "https://oauth2.googleapis.com/token" && request.method == "POST" &&
        request.body.starts_with("grant_type=")) {
        response = {200, R"({"access_token":"test","token_type":"Bearer","expires_in":3600})"};
        return true;
    }
    if (request.method == "POST" && request.url == GceCollection +
        "?requestId=0b000000-0000-0000-0000-000000000000&sourceInstanceTemplate="
        "projects/example-project/global/instanceTemplates/worker-v7" &&
        request.body.find("hz-0b000000000000000000000000000000") != request.body.npos) {
        if (RecoveryEnabled())
            return false;
        response = {200, R"({"name":"insert-recovery","targetId":"2468","status":"PENDING"})"};
        return true;
    }
    if (request.method == "GET" && request.url == std::string(GceBase) + "/operations/insert-recovery") {
        response = {200, RecoveryEnabled() ? R"({"status":"DONE"})" : R"({"status":"RUNNING"})"};
        return true;
    }
    if (request.method == "GET" &&
        request.url == GceCollection + "/hz-0b000000000000000000000000000000?fields=id,status,labels" &&
        RecoveryEnabled()) {
        response = {200, R"({"id":"2468","status":"RUNNING"})"};
        return true;
    }
    if (request.method == "POST" && request.url == GceCollection +
        "?requestId=08000000-0000-0000-0000-000000000000&sourceInstanceTemplate="
        "projects/example-project/global/instanceTemplates/worker-v7" && !gce_created &&
        request.body == "{\"name\":\"" + GceName + "\",\"labels\":{\"horizon-request-id\":\"" +
                        std::string(GceToken) + "\"}}") {
        gce_created = true;
        response = {200, R"({"name":"insert-test","targetId":"1234567890","status":"PENDING"})"};
        return true;
    }
    if (request.method == "DELETE" &&
        request.url == GceInstance + "?requestId=0a000000-0000-0000-0000-000000000000" && !gce_terminated) {
        gce_terminated = true;
        response = {200, R"({"name":"delete-test","targetId":"1234567890","status":"PENDING"})"};
        return true;
    }
    if (request.method != "GET")
        return false;
    if (request.url == std::string(GceBase) + "/operations/insert-test" ||
        request.url == std::string(GceBase) + "/operations/delete-test") {
        response = {200, R"({"status":"DONE"})"};
        return true;
    }
    if (request.url == GceInstance + "?fields=id" || request.url == GceInstance + "?fields=id,status,labels") {
        response = gce_created && !gce_terminated ? HttpResponse{200, R"({"id":"1234567890","status":"RUNNING"})"}
                                                : HttpResponse{404};
        return true;
    }
    return false;
}

}

bool HttpPerform(const HttpRequest &request, HttpResponse &response) {
    response = {};
    if (request.url == "https://ec2.eu-west-2.amazonaws.com/")
        return CallEc2(request, response);
    if (request.url.starts_with(GceBase) || request.url == "https://oauth2.googleapis.com/token")
        return CallGce(request, response);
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
