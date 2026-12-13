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

    calls = {{Ec2, describe, true,
              {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId><instanceType>m7g.large</instanceType>"
                          "<architecture>arm64</architecture><privateIpAddress>10.0.0.5</privateIpAddress><ipAddress>203.0.113.8</ipAddress>"
                          "<networkInterfaceSet><item><privateIpAddress>10.0.1.5</privateIpAddress>"
                          "</item></networkInterfaceSet>"
                          "<tagSet><item><key>Other</key><value>ignored</value></item>"
                          "<item><key>Name</key><value>Build &amp; Test &#x2603;</value></item></tagSet>"}}};
    const auto info = Execute(target, {VmGetInfo, 0, 0});
    assert(info.result.status == VmOk && calls.empty());
    assert(std::string_view(info.info.name) == "Build & Test \xe2\x98\x83");
    assert(std::string_view(info.info.machine_type) == "m7g.large");
    assert(std::string_view(info.info.instance_id) == Id);
    assert(std::string_view(info.info.architecture) == "arm64");
    assert(std::string_view(info.info.internal_ip) == "10.0.0.5");
    assert(std::string_view(info.info.public_ip) == "203.0.113.8");

    calls = {{Ec2, describe, true,
              {VmOk, 200, "<instanceId>i-0123456789abcdef0</instanceId><instanceType>t4g.micro</instanceType>"}}};
    const auto unnamed = Execute(target, {VmGetInfo, 0, 0});
    assert(unnamed.result.status == VmOk && unnamed.info.name[0] == '\0' && calls.empty());
    assert(unnamed.info.internal_ip[0] == '\0' && unnamed.info.public_ip[0] == '\0');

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

    const auto info_url = Gce + "?fields=id,name,machineType,disks/boot,disks/architecture,"
        "networkInterfaces/networkIP,networkInterfaces/accessConfigs/natIP";
    calls = {{info_url, {}, false,
              {VmOk, 200, R"({"id":"18446744073709551615","name":"build-worker","machineType":"zones/europe-west2-a/machineTypes/t2a-standard-2",)"
              R"("disks":[{"boot":false,"architecture":"X86_64"},{"boot":true,"architecture":"ARM64"}],)"
              R"("networkInterfaces":[{"networkIP":"10.20.0.2","accessConfigs":[{"natIP":"198.51.100.9"}]},)"
              R"({"networkIP":"10.30.0.2","accessConfigs":[{"natIP":"203.0.113.10"}]}]})"}}};
    const auto info = Execute(target, {VmGetInfo, 0, 0});
    assert(info.result.status == VmOk && calls.empty());
    assert(std::string_view(info.info.name) == "build-worker");
    assert(std::string_view(info.info.machine_type) == "t2a-standard-2");
    assert(std::string_view(info.info.instance_id) == "18446744073709551615");
    assert(std::string_view(info.info.architecture) == "arm64");
    assert(std::string_view(info.info.internal_ip) == "10.20.0.2");
    assert(std::string_view(info.info.public_ip) == "198.51.100.9");

    calls = {{info_url, {}, false,
              {VmOk, 200, R"({"id":"18446744073709551615","name":"build-worker","machineType":"t2a-standard-2",)"
                          R"("networkInterfaces":[{"networkIP":"10.20.0.2"}]})"}}};
    const auto internal_only = Execute(target, {VmGetInfo, 0, 0});
    assert(internal_only.result.status == VmOk && calls.empty());
    assert(std::string_view(internal_only.info.internal_ip) == "10.20.0.2");
    assert(internal_only.info.public_ip[0] == '\0' && internal_only.info.architecture[0] == '\0');

    calls = {{info_url, {}, false, {VmOk, 200, R"({"id":"18446744073709551615","name":"build-worker","machineType":"zones/example/"})"}}};
    assert(Execute(target, {VmGetInfo, 0, 0}).result.status == VmProviderError && calls.empty());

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

void UsageCases() {
    using namespace kumo::vm::wire;
    VmUsageWindow window{};
    assert(ResolveUsageWindow(window) == VmOk);
    assert(window.start_time == 1767225600 && window.end_time == 1767229200 &&
           window.bucket_seconds == 300);

    VmUsageWindow unaligned = window;
    ++unaligned.start_time;
    assert(ResolveUsageWindow(unaligned) == VmInvalidArgument);
    VmUsageWindow oversized = window;
    oversized.start_time = oversized.end_time - (VmMaxUsageSamples + 1) * 300;
    assert(ResolveUsageWindow(oversized) == VmInvalidArgument);

    const Target aws{.region = "eu-west-2", .instance = Id, .provider = kumo::cloud::Cloud::Aws};
    constexpr char monitor[] = "https://monitoring.eu-west-2.amazonaws.com/";
    const auto aws_form = [](const char *metric, const char *stat) {
        return std::string("Action=GetMetricStatistics&Version=2010-08-01&Namespace=AWS%2FEC2&MetricName=") +
            metric + "&Dimensions.member.1.Name=InstanceId&Dimensions.member.1.Value=" + Id +
            "&Statistics.member.1=" + stat + "&Period=300&StartTime=2026-01-01T00%3A00%3A00Z"
            "&EndTime=2026-01-01T01%3A00%3A00Z";
    };
    calls = {{monitor, aws_form("CPUUtilization", "Average"), true,
              {VmOk, 200, "<GetMetricStatisticsResult><Datapoints>"
                          "<member><Timestamp>2026-01-01T00:10:00Z</Timestamp><Average>12.5</Average></member>"
                          "<member><Timestamp>2026-01-01T00:00:00Z</Timestamp><Average>0</Average></member>"
                          "</Datapoints></GetMetricStatisticsResult>"}}};
    auto reply = ExecuteUsage(aws, UsageRequest{window, VmGetCpuUsage, 0});
    assert(reply.result.status == VmOk && reply.usage->sample_count == 12 && calls.empty());
    assert(reply.usage->samples[0].available == VmUsageHasCpu && reply.usage->samples[0].cpu_percent == 0);
    assert(reply.usage->samples[1].available == 0);
    assert(reply.usage->samples[2].available == VmUsageHasCpu && reply.usage->samples[2].cpu_percent == 12.5);

    calls = {
        {monitor, aws_form("NetworkIn", "Sum"), true,
         {VmOk, 200, "<GetMetricStatisticsResult><Datapoints><member>"
                     "<Timestamp>2026-01-01T00:05:00Z</Timestamp><Sum>1234.0</Sum>"
                     "</member></Datapoints></GetMetricStatisticsResult>"}},
        {monitor, aws_form("NetworkOut", "Sum"), true,
         {VmOk, 200, "<GetMetricStatisticsResult><Datapoints/></GetMetricStatisticsResult>"}},
    };
    reply = ExecuteUsage(aws, UsageRequest{window, VmGetNetworkUsage, 0});
    assert(reply.result.status == VmOk && calls.empty());
    assert(reply.usage->samples[1].available == VmUsageHasReceived && reply.usage->samples[1].bytes_received == 1234);

    const Target gce{.project = "example", .zone = "europe-west2-a", .instance = "build-worker",
                     .provider = kumo::cloud::Cloud::Gcp};
    const Expected gce_info{Gce + "?fields=id,name,machineType,disks/boot,disks/architecture,"
                            "networkInterfaces/networkIP,networkInterfaces/accessConfigs/natIP", {}, false,
                            {VmOk, 200, R"({"id":"123","name":"build-worker","machineType":"t2a-standard-2"})"}};
    const auto gce_metric = [](const char *metric, const char *aligner, const char *reducer) {
        return std::string("https://monitoring.googleapis.com/v3/projects/example/timeSeries?filter=")
            + "metric.type%3D%22compute.googleapis.com%2Finstance%2F" + metric +
            "%22%20AND%20resource.type%3D%22gce_instance%22%20AND%20resource.labels.instance_id%3D%22123%22"
            "%20AND%20resource.labels.project_id%3D%22example%22%20AND%20resource.labels.zone%3D%22europe-west2-a%22"
            "&interval.startTime=2026-01-01T00%3A00%3A00Z&interval.endTime=2026-01-01T01%3A00%3A00Z"
            "&aggregation.alignmentPeriod=300s&aggregation.perSeriesAligner=" + aligner +
            "&aggregation.crossSeriesReducer=" + reducer + "&view=FULL&pageSize=289";
    };
    calls = {gce_info, {gce_metric("cpu%2Futilization", "ALIGN_MEAN", "REDUCE_MEAN"), {}, false,
                       {VmOk, 200, R"({"timeSeries":[{"points":[{"interval":{"endTime":"2026-01-01T00:05:00Z"},)"
                                   R"("value":{"doubleValue":0.25}}]}]})"}}};
    reply = ExecuteUsage(gce, UsageRequest{window, VmGetCpuUsage, 0});
    assert(reply.result.status == VmOk && calls.empty());
    assert(reply.usage->samples[0].available == VmUsageHasCpu && reply.usage->samples[0].cpu_percent == 25);

    calls = {gce_info,
             {gce_metric("network%2Freceived_bytes_count", "ALIGN_SUM", "REDUCE_SUM"), {}, false, {VmOk, 200, "{}"}},
             {gce_metric("network%2Fsent_bytes_count", "ALIGN_SUM", "REDUCE_SUM"), {}, false,
              {VmOk, 200, R"({"timeSeries":[{"points":[{"interval":{"endTime":"2026-01-01T01:00:00Z"},)"
                          R"("value":{"int64Value":"9007199254740993"}}]}]})"}}};
    reply = ExecuteUsage(gce, UsageRequest{window, VmGetNetworkUsage, 0});
    assert(reply.result.status == VmOk && calls.empty());
    assert(reply.usage->samples[11].available == VmUsageHasSent &&
           reply.usage->samples[11].bytes_sent == 9007199254740993ULL);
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

bool NetworkTime(u64 &wall) {
    wall = 1767229323; // 2026-01-01T01:02:03Z
    return true;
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
    assert(region == "eu-west-2" && (service == "ec2" || service == "monitoring") && request.starts_with("POST\n/\n\n"));
    assert(request.find("x-amz-security-token:mock-session\n") != request.npos);
    assert(headers.ends_with(";x-amz-security-token"));
    out = "mock-signature";
    return true;
}

} // namespace cloud_metadata::client

int main() {
    Ec2Cases();
    GceCases();
    UsageCases();
    std::puts("EC2 and GCE VM provider tests passed");
}
