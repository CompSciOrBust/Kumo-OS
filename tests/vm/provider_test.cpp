#include "http.hpp"

#include <cassert>
#include <cstdio>
#include <deque>

using namespace kumo::vm;

namespace {

struct Expected {
    std::string url, form;
    bool post;
    HttpReply reply;
};

std::deque<Expected> calls;
constexpr char Ec2[] = "https://ec2.eu-west-2.amazonaws.com/";
constexpr char GceZone[] = "https://compute.googleapis.com/compute/v1/projects/example/zones/europe-west2-a";
const std::string Gce = std::string(GceZone) + "/instances/build-worker";
constexpr char Id[] = "i-0123456789abcdef0";
constexpr char Query[] = "&Version=2016-11-15&InstanceId.1=i-0123456789abcdef0";

void Ec2Cases() {
    const Target target{.region = "eu-west-2", .instance = Id, .provider = kumo::cloud::Cloud::Aws};
    calls = {
        {Ec2, std::string("Action=StartInstances") + Query, true, {VmOk, 200, "<StartInstancesResponse/>"}},
        {Ec2, std::string("Action=DescribeInstances") + Query, true,
         {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId><instanceState><name>running</name></instanceState>"}},
    };
    assert(Execute(target, {VmStart, 0, 0}).result.status == VmOk && calls.empty());

    calls = {{Ec2, std::string("Action=StopInstances") + Query, true, {.transport = VmOutcomeUnknown}}};
    assert(Execute(target, {VmStop, 0, 0}).result.status == VmOutcomeUnknown && calls.empty());

    calls = {
        {Ec2, std::string("Action=StopInstances") + Query, true, {VmOk, 200, "<StopInstancesResponse/>"}},
    };
    for (int i = 0; i < 44; ++i)
        calls.push_back({Ec2, std::string("Action=DescribeInstances") + Query, true, {VmUnavailable}});
    assert(Execute(target, {VmStop, 0, 0}).result.status == VmOutcomeUnknown && calls.empty());

    const auto describe = std::string("Action=DescribeInstances") + Query;
    calls = {{Ec2, describe, true,
              {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId><instanceState><name>pending</name></instanceState>"}}};
    auto state = Execute(target, {VmGetState, 0, 0});
    assert(state.result.status == VmOk && state.state == VmStateStarting && calls.empty());

    calls = {{Ec2, describe, true, {VmOk, 200, "<reservationSet/>"}}};
    assert(Execute(target, {VmGetState, 0, 0}).result.status == VmNotFound && calls.empty());

    const auto reboot = std::string("Action=RebootInstances") + Query;
    calls = {{Ec2, reboot, true, {VmOk, 200, "<RebootInstancesResponse><return>true</return></RebootInstancesResponse>"}}};
    assert(Execute(target, {VmReboot, 0, 0}).result.status == VmOk && calls.empty());
    assert(Execute(target, {VmReset, 0, 0}).result.status == VmInvalidArgument);

    const auto console_form = std::string("Action=GetConsoleOutput&Version=2016-11-15&InstanceId=") + Id;
    calls = {{Ec2, console_form, true,
              {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId>"
                          "<timestamp>2026-12-08T10:00:00Z</timestamp><output>QQBC</output>"}}};
    const auto console = Execute(target, {VmGetSerialOutput, 0, 0});
    assert(console.result.status == VmOk && console.result.serial_size == 3 && calls.empty());
    assert(console.serial == std::string("A\0B", 3) && console.result.serial_flags == VmSerialHasTimestamp);
    assert(std::string_view(console.result.serial_timestamp) == "2026-12-08T10:00:00Z");

    calls = {{Ec2, console_form, true, {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId><output>A!==</output>"}}};
    assert(Execute(target, {VmGetSerialOutput, 1, 0}).result.status == VmProviderError && calls.empty());
}

void GceCases() {
    const Target target{.project = "example", .zone = "europe-west2-a", .instance = "build-worker",
                        .provider = kumo::cloud::Cloud::Gcp};
    const auto operation_url = std::string(GceZone) + "/operations/operation-1";
    calls = {
        {Gce + "/stop", {}, true, {VmOk, 200, R"({"name":"operation-1","status":"PENDING"})"}},
    };
    // A graceful GCE stop can take over two minutes before the operation is done.
    for (int i = 0; i < 60; ++i)
        calls.push_back({operation_url, {}, false, {VmOk, 200, R"({"name":"operation-1","status":"RUNNING"})"}});
    calls.push_back({operation_url, {}, false, {VmOk, 200, R"({"name":"operation-1","status":"DONE"})"}});
    assert(Execute(target, {VmStop, 0, 0}).result.status == VmOk && calls.empty());

    calls = {{Gce + "/start", {}, true,
              {VmOk, 200, R"({"name":"operation-1","status":"DONE","error":{"errors":[{"code":"FAILED"}]}})"}}};
    assert(Execute(target, {VmStart, 0, 0}).result.status == VmProviderError && calls.empty());

    calls = {{Gce + "/start", {}, true,
              {VmOk, 200, R"({"name":"../instances/other","status":"PENDING"})"}}};
    assert(Execute(target, {VmStart, 0, 0}).result.status == VmOutcomeUnknown && calls.empty());

    constexpr std::pair<std::string_view, VmState> states[] = {
        {"TERMINATED", VmStateStopped}, {"RUNNING", VmStateRunning},
        {"STAGING", VmStateStarting}, {"STOPPING", VmStateStopping},
        {"SUSPENDED", VmStateSuspended}, {"NEW_PROVIDER_STATE", VmStateUnknown},
    };
    for (const auto &[name, expected] : states) {
        calls = {{Gce + "?fields=status", {}, false,
                  {VmOk, 200, "{\"status\":\"" + std::string(name) + "\"}"}}};
        const auto state = Execute(target, {VmGetState, 0, 0});
        assert(state.result.status == VmOk && state.state == expected && calls.empty());
    }

    calls = {
        {Gce + "/reset", {}, true, {VmOk, 200, R"({"name":"operation-1","status":"RUNNING"})"}},
        {operation_url, {}, false, {VmOk, 200, R"({"name":"operation-1","status":"DONE"})"}},
    };
    assert(Execute(target, {VmReset, 0, 0}).result.status == VmOk && calls.empty());
    assert(Execute(target, {VmReboot, 0, 0}).result.status == VmInvalidArgument);

    calls = {{Gce + "/serialPort?port=2&start=12", {}, false,
              {VmOk, 200, R"({"contents":"abc\n","start":"32","next":"36"})"}}};
    const auto console = Execute(target, {VmGetSerialOutput, 2, 12});
    assert(console.result.status == VmOk && console.result.serial_flags == VmSerialHasOffsets && calls.empty());
    assert(console.result.serial_start == 32 && console.result.serial_next == 36 && console.serial == "abc\n");
}

} // namespace

namespace kumo::vm {

HttpReply Fetch(const std::string &url, const std::string *form, std::initializer_list<const char *>,
                size_t, long) {
    assert(!calls.empty());
    auto expected = std::move(calls.front());
    calls.pop_front();
    assert(url == expected.url && (form != nullptr) == expected.post);
    assert(!form || *form == expected.form);
    return expected.reply;
}

bool GetAwsIdentity(const Target &, cloud::AwsCredentials &out) {
    out = {"EXAMPLE", "mock-secret", "mock-session"};
    return true;
}

bool GetGoogleToken(const Target &, std::string &out) {
    out = "mock-token";
    return true;
}

} // namespace kumo::vm

namespace cloud_metadata::client {

bool SignAwsV4(std::string_view, std::string_view, std::string_view, std::string_view region,
               std::string_view service, std::string_view request, std::string_view headers, std::string &out) {
    assert(region == "eu-west-2" && service == "ec2" && request.starts_with("POST\n/\n\n"));
    assert(request.find("x-amz-security-token:mock-session\n") != request.npos);
    assert(headers.ends_with(";x-amz-security-token"));
    out = "mock-signature";
    return true;
}

} // namespace cloud_metadata::client

int main() {
    Ec2Cases();
    GceCases();
    std::puts("EC2 and GCE VM provider tests passed");
}
