#include "http.hpp"

#include <kumo/cloud/aws_query_signing.hpp>

#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <rapidjson/stringbuffer.h>

namespace kumo::vm {
namespace {

constexpr size_t ControlLimit = 128 * 1024;
constexpr size_t SerialWireLimit = 6 * VmMaxSerialBytes + ControlLimit;
constexpr u64 PollInterval = 2'000'000'000;
constexpr u64 PollDuration = 90'000'000'000;
// GCE allows up to 120 seconds for guest shutdown before finalizing the operation.
constexpr u64 GceStopPollDuration = 180'000'000'000;

u64 Now() {
    return armTicksToNs(armGetSystemTick());
}

std::string_view Field(const rapidjson::Value &object, const char *key) {
    if (!object.IsObject())
        return {};
    const auto found = object.FindMember(key);
    return found == object.MemberEnd() ? std::string_view{} : cloud::AsString(found->value);
}

rapidjson::Document Parse(const HttpReply &reply) {
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
        reply.body.data(), reply.body.size());
    return doc;
}

// EC2 Query returns scalar XML fields. Never expand entities or follow links.
std::string_view Element(std::string_view xml, std::string_view name) {
    const auto open = "<" + std::string(name) + ">";
    const auto close = "</" + std::string(name) + ">";
    const auto begin = xml.find(open);
    if (begin == xml.npos)
        return {};
    const auto start = begin + open.size();
    const auto end = xml.find(close, start);
    if (end == xml.npos || xml.find(open, start) != xml.npos)
        return {};
    return xml.substr(start, end - start);
}

std::string_view Scalar(std::string_view xml, std::string_view name) {
    const auto value = Element(xml, name);
    return value.find_first_of("<&") == value.npos ? value : std::string_view{};
}

bool DecodeConsole(std::string_view input, std::string &out) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned value = 0, bits = 0, digits = 0, padding = 0;
    for (const char ch : input) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            continue;
        if (ch == '=') {
            if (++padding > 2)
                return false;
            continue;
        }
        const auto digit = alphabet.find(ch);
        if (digit == alphabet.npos || padding)
            return false;
        ++digits;
        value = (value << 6) | static_cast<unsigned>(digit);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out.size() == VmMaxSerialBytes)
                return false;
            out.push_back(static_cast<char>((value >> bits) & 0xff));
        }
    }
    return (digits + padding) % 4 == 0 && (value & ((1u << bits) - 1)) == 0;
}

Reply WithStatus(VmStatus status, long http_status = 0) {
    return {.result = {.status = status, .http_status = static_cast<u32>(http_status)}};
}

VmStatus StatusOf(const HttpReply &reply, bool mutation) {
    if (reply.transport != VmOk)
        return !mutation && reply.transport == VmOutcomeUnknown ? VmUnavailable : reply.transport;
    if (reply.status == 200)
        return VmOk;
    if (reply.status == 401 || reply.status == 403)
        return VmAccessDenied;
    if (reply.status == 404)
        return VmNotFound;
    if (reply.status >= 500 || reply.status == 408)
        return mutation ? VmOutcomeUnknown : VmUnavailable;
    return VmProviderError;
}

HttpReply AwsQuery(const Target &target, std::string_view service, const std::string &form, size_t limit) {
    cloud::AwsCredentials credentials;
    if (!GetAwsIdentity(target, credentials))
        return {};
    const auto host = std::string(service) + "." + target.region +
                      (target.region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
    constexpr char ContentType[] = "application/x-www-form-urlencoded";
    char stamp[32];
    std::string authorization;
    if (!cloud::SignRegionalAwsPost(credentials, host, target.region, service, ContentType, {}, form,
                                    stamp, authorization))
        return {};
    const auto auth = "Authorization: " + authorization;
    const auto date = "X-Amz-Date: " + std::string(stamp);
    const auto session = credentials.session_token.empty()
        ? std::string{} : "X-Amz-Security-Token: " + credentials.session_token;
    return Fetch("https://" + host + "/", &form,
                 {"Content-Type: application/x-www-form-urlencoded", auth.c_str(), date.c_str(), session.c_str()},
                 limit);
}

HttpReply Ec2Query(const Target &target, const char *action, bool console = false) {
    const auto form = "Action=" + std::string(action) + "&Version=2016-11-15" +
                      (console ? "&InstanceId=" : "&InstanceId.1=") + target.instance;
    return AwsQuery(target, "ec2", form, console ? SerialWireLimit : ControlLimit);
}

VmStatus Ec2Status(const HttpReply &reply, bool mutation) {
    if (reply.transport == VmOk && reply.status >= 400 && reply.status < 500) {
        const auto code = Scalar(reply.body, "Code");
        if (code == "InvalidInstanceID.NotFound")
            return VmNotFound;
        if (code == "UnauthorizedOperation" || code == "AuthFailure")
            return VmAccessDenied;
    }
    return StatusOf(reply, mutation);
}

Reply Ec2Console(const Target &target) {
    const auto response = Ec2Query(target, "GetConsoleOutput", true);
    const auto status = Ec2Status(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);
    if (Scalar(response.body, "instanceId") != target.instance)
        return WithStatus(VmProviderError, response.status);

    auto reply = WithStatus(VmOk, response.status);
    if (!DecodeConsole(Element(response.body, "output"), reply.serial))
        return WithStatus(VmProviderError, response.status);
    const auto stamp = Scalar(response.body, "timestamp");
    if (!stamp.empty() && stamp.size() < sizeof(reply.result.serial_timestamp)) {
        std::memcpy(reply.result.serial_timestamp, stamp.data(), stamp.size());
        reply.result.serial_flags = VmSerialHasTimestamp;
    }
    reply.result.serial_size = reply.serial.size();
    return reply;
}

bool DecodeTag(std::string_view value, rapidjson::StringBuffer &out) {
    constexpr std::pair<std::string_view, char> entities[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
    };
    while (!value.empty()) {
        const auto ch = value.front();
        value.remove_prefix(1);
        if (ch == '<' || ch == '\0')
            return false;
        if (ch != '&') {
            out.Put(ch);
            continue;
        }

        const auto end = value.find(';');
        if (end == value.npos)
            return false;
        auto entity = value.substr(0, end);
        value.remove_prefix(end + 1);
        const auto named = std::ranges::find(entities, entity, [](const auto &item) { return item.first; });
        if (!entity.starts_with('#')) {
            if (named == std::end(entities))
                return false;
            out.Put(named->second);
            continue;
        }

        entity.remove_prefix(1);
        const bool hex = entity.starts_with('x');
        if (hex)
            entity.remove_prefix(1);
        unsigned codepoint = 0;
        const auto last = entity.data() + entity.size();
        const auto [ptr, error] = std::from_chars(entity.data(), last, codepoint, hex ? 16 : 10);
        if (error != std::errc{} || ptr != last || !codepoint || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff))
            return false;
        rapidjson::UTF8<>::Encode(out, codepoint);
    }
    return true;
}

std::string_view Ec2Name(std::string_view xml) {
    auto tags = Element(xml, "tagSet");
    constexpr std::string_view close = "</item>";
    for (auto end = tags.find(close); end != tags.npos; end = tags.find(close)) {
        const auto item = Element(tags.substr(0, end + close.size()), "item");
        if (Scalar(item, "key") == "Name")
            return Element(item, "value");
        tags.remove_prefix(end + close.size());
    }
    return {};
}

template <size_t Size>
bool CopyInfoField(std::string_view value, char (&out)[Size]) {
    if (value.size() >= Size || value.find('\0') != value.npos)
        return false;
    value.copy(out, value.size());
    return true;
}

bool CopyIpv4(std::string_view address, char (&out)[16]) {
    if (!CopyInfoField(address, out))
        return false;
    in_addr parsed{};
    return address.empty() || inet_pton(AF_INET, out, &parsed) == 1;
}

Reply InstanceInfo(std::string_view id, std::string_view name, std::string_view machine_type,
                   std::string_view architecture, std::string_view internal_ip, std::string_view public_ip,
                   long http_status) {
    auto reply = WithStatus(VmOk, http_status);
    if (id.empty() || machine_type.empty() ||
        !CopyInfoField(id, reply.info.instance_id) || !CopyInfoField(name, reply.info.name) ||
        !CopyInfoField(machine_type, reply.info.machine_type) || !CopyInfoField(architecture, reply.info.architecture) ||
        !CopyIpv4(internal_ip, reply.info.internal_ip) || !CopyIpv4(public_ip, reply.info.public_ip))
        return WithStatus(VmProviderError, http_status);
    return reply;
}

Reply Ec2Describe(const Target &target, bool info = false) {
    const auto response = Ec2Query(target, "DescribeInstances");
    const auto status = Ec2Status(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto id = Scalar(response.body, "instanceId");
    if (id.empty() && (response.body.find("<reservationSet/>") != std::string::npos ||
                       response.body.find("<reservationSet />") != std::string::npos))
        return WithStatus(VmNotFound, response.status);

    if (id != target.instance)
        return WithStatus(VmProviderError, response.status);
    if (info) {
        // Interface records can repeat fields such as privateIpAddress.
        auto instance = response.body;
        constexpr std::string_view interface_end = "</networkInterfaceSet>";
        const auto start = instance.find("<networkInterfaceSet>");
        if (start != instance.npos) {
            const auto end = instance.find(interface_end, start);
            if (end == instance.npos)
                return WithStatus(VmProviderError, response.status);
            instance.erase(start, end + interface_end.size() - start);
        }

        rapidjson::StringBuffer name;
        if (!DecodeTag(Ec2Name(instance), name))
            return WithStatus(VmProviderError, response.status);
        return InstanceInfo(id, {name.GetString(), name.GetSize()}, Scalar(instance, "instanceType"),
                            Scalar(instance, "architecture"), Scalar(instance, "privateIpAddress"),
                            Scalar(instance, "ipAddress"), response.status);
    }

    const auto state = Scalar(Element(response.body, "instanceState"), "name");
    if (state.empty())
        return WithStatus(VmProviderError, response.status);

    constexpr std::pair<std::string_view, VmState> states[] = {
        {"pending", VmStateStarting},
        {"running", VmStateRunning},
        {"stopping", VmStateStopping},
        {"stopped", VmStateStopped},
        {"shutting-down", VmStateTerminating},
        {"terminated", VmStateTerminated},
    };
    auto reply = WithStatus(VmOk, response.status);
    for (const auto &[name, mapped] : states)
        if (state == name)
            reply.state = mapped;
    return reply;
}

Reply Ec2Reboot(const Target &target) {
    const auto response = Ec2Query(target, "RebootInstances");
    const auto status = Ec2Status(response, true);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto accepted = Scalar(response.body, "return");
    if (accepted == "true")
        return WithStatus(VmOk, response.status);
    return WithStatus(accepted == "false" ? VmProviderError : VmOutcomeUnknown, response.status);
}

Reply Ec2Lifecycle(const Target &target, bool start) {
    auto response = Ec2Query(target, start ? "StartInstances" : "StopInstances");
    const auto status = Ec2Status(response, true);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto wanted = start ? "running" : "stopped";
    if (Scalar(response.body, "instanceId") == target.instance &&
        Scalar(Element(response.body, "currentState"), "name") == wanted)
        return WithStatus(VmOk, response.status);

    const auto deadline = Now() + PollDuration;
    while (Now() + PollInterval < deadline) {
        svcSleepThread(PollInterval);
        const auto state = Ec2Describe(target);
        response.status = state.result.http_status;
        if (state.result.status != VmOk)
            continue;
        if (state.state == (start ? VmStateRunning : VmStateStopped))
            return WithStatus(VmOk, response.status);
        if (state.state == VmStateTerminating || state.state == VmStateTerminated)
            return WithStatus(VmProviderError, response.status);
    }
    return WithStatus(VmOutcomeUnknown, response.status);
}

HttpReply GceRequest(const Target &target, const std::string &url, bool mutation = false, bool serial = false) {
    std::string token;
    if (!GetGoogleToken(target, token))
        return {};
    const auto auth = "Authorization: Bearer " + token;
    const std::string empty;
    return Fetch(url, mutation ? &empty : nullptr, {auth.c_str()}, serial ? SerialWireLimit : ControlLimit);
}

bool ParseOffset(std::string_view field, s64 &number) {
    if (field.empty())
        return false;
    const auto end = field.data() + field.size();
    const auto result = std::from_chars(field.data(), end, number);
    return result.ec == std::errc{} && result.ptr == end && number >= 0;
}

Reply GceConsole(const Target &target, const std::string &url, const wire::Request &request) {
    const auto response = GceRequest(target, url + "/serialPort?port=" +
                                     std::to_string(request.port ? request.port : 1) +
                                     "&start=" + std::to_string(request.offset), false, true);
    const auto status = StatusOf(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto doc = Parse(response);
    auto reply = WithStatus(VmOk, response.status);
    if (doc.HasParseError() || !doc.IsObject() || (doc.HasMember("contents") && !doc["contents"].IsString()) ||
        !ParseOffset(Field(doc, "start"), reply.result.serial_start) ||
        !ParseOffset(Field(doc, "next"), reply.result.serial_next) ||
        reply.result.serial_next < reply.result.serial_start)
        return WithStatus(VmProviderError, response.status);

    const auto contents = Field(doc, "contents");
    if (contents.size() > VmMaxSerialBytes)
        return WithStatus(VmProviderError, response.status);
    reply.serial = contents;
    reply.result.serial_size = contents.size();
    reply.result.serial_flags = VmSerialHasOffsets;
    return reply;
}

const rapidjson::Value *FirstArrayEntry(const rapidjson::Value &object, const char *field) {
    if (!object.IsObject())
        return nullptr;
    const auto member = object.FindMember(field);
    return member != object.MemberEnd() && member->value.IsArray() && !member->value.Empty()
        ? &member->value[0u] : nullptr;
}

std::string_view GceArchitecture(const rapidjson::Value &instance) {
    const auto disks = instance.FindMember("disks");
    if (disks == instance.MemberEnd() || !disks->value.IsArray())
        return {};
    for (const auto &disk : disks->value.GetArray()) {
        if (!disk.IsObject() || !disk.HasMember("boot") || !disk["boot"].IsTrue())
            continue;
        const auto architecture = Field(disk, "architecture");
        if (architecture == "ARM64")
            return "arm64";
        if (architecture == "X86_64")
            return "x86_64";
        break;
    }
    return {};
}

Reply GceInfo(const Target &target, const std::string &url) {
    const auto response = GceRequest(target, url + "?fields=id,name,machineType,disks/boot,disks/architecture,"
        "networkInterfaces/networkIP,networkInterfaces/accessConfigs/natIP");
    const auto status = StatusOf(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto instance = Parse(response);
    const auto name = Field(instance, "name");
    if (instance.HasParseError() || !instance.IsObject() || name != target.instance)
        return WithStatus(VmProviderError, response.status);

    auto machine_type = Field(instance, "machineType");
    const auto slash = machine_type.rfind('/');
    if (slash != machine_type.npos)
        machine_type.remove_prefix(slash + 1);
    const auto *interface = FirstArrayEntry(instance, "networkInterfaces");
    const auto *access = interface ? FirstArrayEntry(*interface, "accessConfigs") : nullptr;
    return InstanceInfo(Field(instance, "id"), name, machine_type, GceArchitecture(instance),
                        interface ? Field(*interface, "networkIP") : std::string_view{},
                        access ? Field(*access, "natIP") : std::string_view{}, response.status);
}

Reply GceState(const Target &target, const std::string &url) {
    const auto response = GceRequest(target, url + "?fields=status");
    const auto status = StatusOf(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto instance = Parse(response);
    const auto state = Field(instance, "status");
    if (instance.HasParseError() || state.empty())
        return WithStatus(VmProviderError, response.status);

    constexpr std::pair<std::string_view, VmState> states[] = {
        {"PENDING", VmStateStarting},
        {"PROVISIONING", VmStateStarting},
        {"STAGING", VmStateStarting},
        {"RUNNING", VmStateRunning},
        {"PENDING_STOP", VmStateStopping},
        {"STOPPING", VmStateStopping},
        {"TERMINATED", VmStateStopped},
        {"SUSPENDING", VmStateSuspending},
        {"SUSPENDED", VmStateSuspended},
        {"REPAIRING", VmStateRepairing},
    };
    auto reply = WithStatus(VmOk, response.status);
    for (const auto &[name, mapped] : states)
        if (state == name)
            reply.state = mapped;
    return reply;
}

bool ValidOperationName(std::string_view name) {
    return !name.empty() && name.size() <= 128 && std::ranges::all_of(name, [](char ch) {
        return cloud::AsciiLowerOrDigit(ch) || ch == '-';
    });
}

Reply GceLifecycle(const Target &target, const std::string &zone, const std::string &url, VmAction action) {
    const auto path = action == VmStart ? "/start" : action == VmStop ? "/stop" : "/reset";
    auto response = GceRequest(target, url + path, true);
    const auto status = StatusOf(response, true);
    if (status != VmOk)
        return WithStatus(status, response.status);

    auto operation = Parse(response);
    const std::string name(Field(operation, "name"));
    if (operation.HasParseError() || !ValidOperationName(name))
        return WithStatus(VmOutcomeUnknown, response.status);

    const auto operation_url = zone + "/operations/" + name;
    const auto deadline = Now() + (action == VmStop ? GceStopPollDuration : PollDuration);
    for (;;) {
        if (!operation.HasParseError() && Field(operation, "name") == name && Field(operation, "status") == "DONE") {
            const bool failed = operation.HasMember("error") || operation.HasMember("httpErrorStatusCode");
            return WithStatus(failed ? VmProviderError : VmOk, response.status);
        }
        if (Now() + PollInterval >= deadline)
            return WithStatus(VmOutcomeUnknown, response.status);
        svcSleepThread(PollInterval);
        response = GceRequest(target, operation_url);
        if (StatusOf(response, false) == VmOk)
            operation = Parse(response);
    }
}

enum class Metric { Cpu, Received, Sent };

struct MetricSpec {
    Metric metric;
    const char *aws_name;
    const char *gce_name;
};

constexpr MetricSpec CpuMetric{Metric::Cpu, "CPUUtilization", "cpu/utilization"};
constexpr MetricSpec ReceivedMetric{Metric::Received, "NetworkIn", "network/received_bytes_count"};
constexpr MetricSpec SentMetric{Metric::Sent, "NetworkOut", "network/sent_bytes_count"};

std::string EncodeQuery(std::string_view input) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (unsigned char ch : input) {
        if (cloud::AsciiLowerOrDigit(ch) || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_' || ch == '.') {
            encoded += static_cast<char>(ch);
        } else {
            encoded += '%';
            encoded += hex[ch >> 4];
            encoded += hex[ch & 15];
        }
    }
    return encoded;
}

std::string MetricTime(u64 timestamp) {
    const time_t seconds = timestamp;
    tm utc{};
    char text[24];
    if (!gmtime_r(&seconds, &utc) || !std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc))
        return {};
    return text;
}

template<class Number>
bool ParseNumber(std::string_view text, Number &value) {
    if (text.empty())
        return false;
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    return error == std::errc{} && ptr == end;
}

bool ParseNumber(std::string_view text, double &value) {
    if (text.empty())
        return false;
    const std::string terminated(text);
    char *end{};
    value = std::strtod(terminated.c_str(), &end);
    return end == terminated.c_str() + terminated.size() && std::isfinite(value);
}

bool ParseMetricTime(std::string_view text, u64 &timestamp) {
    using namespace std::chrono;
    if (text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text.back() != 'Z')
        return false;
    if (text.size() > 20 &&
        (text[19] != '.' || text.size() == 21 ||
         !std::ranges::all_of(text.substr(20, text.size() - 21), [](char ch) { return ch >= '0' && ch <= '9'; })))
        return false;
    unsigned year_value, month_value, day_value, hour, minute, second;
    if (!ParseNumber(text.substr(0, 4), year_value) || !ParseNumber(text.substr(5, 2), month_value) ||
        !ParseNumber(text.substr(8, 2), day_value) || !ParseNumber(text.substr(11, 2), hour) ||
        !ParseNumber(text.substr(14, 2), minute) || !ParseNumber(text.substr(17, 2), second) ||
        year_value < 1970 || hour > 23 || minute > 59 || second > 59)
        return false;
    const year_month_day date{year{static_cast<int>(year_value)}, month{month_value}, day{day_value}};
    if (!date.ok())
        return false;
    timestamp = duration_cast<seconds>(sys_days(date).time_since_epoch()).count()
              + hour * 3600 + minute * 60 + second;
    return true;
}

u32 MetricFlag(Metric metric) {
    switch (metric) {
        case Metric::Cpu: return VmUsageHasCpu;
        case Metric::Received: return VmUsageHasReceived;
        case Metric::Sent: return VmUsageHasSent;
    }
    return 0;
}

bool StoreMetric(VmUsageHistory &history, Metric metric, u64 timestamp, double cpu, u64 bytes) {
    const auto &window = history.window;
    if (timestamp < window.start_time || timestamp >= window.end_time ||
        (timestamp - window.start_time) % window.bucket_seconds)
        return false;
    auto &sample = history.samples[(timestamp - window.start_time) / window.bucket_seconds];
    const auto flag = MetricFlag(metric);
    if (sample.available & flag)
        return false;
    switch (metric) {
        case Metric::Cpu:
            if (!std::isfinite(cpu) || cpu < 0)
                return false;
            sample.cpu_percent = cpu;
            break;
        case Metric::Received: sample.bytes_received = bytes; break;
        case Metric::Sent: sample.bytes_sent = bytes; break;
    }
    sample.available |= flag;
    return true;
}

VmStatus AwsMetric(const Target &target, const MetricSpec &spec, VmUsageHistory &history) {
    const bool cpu = spec.metric == Metric::Cpu;
    const auto &window = history.window;
    const auto form = "Action=GetMetricStatistics&Version=2010-08-01&Namespace=AWS%2FEC2&MetricName=" +
        std::string(spec.aws_name) + "&Dimensions.member.1.Name=InstanceId&Dimensions.member.1.Value=" +
        target.instance + "&Statistics.member.1=" + (cpu ? "Average" : "Sum") +
        "&Period=" + std::to_string(window.bucket_seconds) +
        "&StartTime=" + EncodeQuery(MetricTime(window.start_time)) +
        "&EndTime=" + EncodeQuery(MetricTime(window.end_time));
    const auto response = AwsQuery(target, "monitoring", form, ControlLimit);
    if (const auto status = Ec2Status(response, false); status != VmOk)
        return status;

    const auto xml = Element(response.body, "GetMetricStatisticsResult");
    if (xml.empty())
        return VmProviderError;
    auto points = Element(xml, "Datapoints");
    if (points.empty() && xml.find("<Datapoints>") == xml.npos &&
        xml.find("<Datapoints/>") == xml.npos && xml.find("<Datapoints />") == xml.npos)
        return VmProviderError;
    constexpr std::string_view member_end = "</member>";
    for (auto start = points.find("<member>"); start != points.npos; start = points.find("<member>")) {
        const auto end = points.find(member_end, start);
        if (end == points.npos)
            return VmProviderError;
        const auto point = points.substr(start, end + member_end.size() - start);
        u64 timestamp{}, bytes{};
        double value{};
        if (!ParseMetricTime(Scalar(point, "Timestamp"), timestamp) ||
            !ParseNumber(Scalar(point, cpu ? "Average" : "Sum"), value))
            return VmProviderError;
        if (!cpu) {
            // CloudWatch serializes byte counts as doubles.
            if (!std::isfinite(value) || value < 0 || value >= 0x1p64 || std::trunc(value) != value)
                return VmProviderError;
            bytes = static_cast<u64>(value);
        }
        if (!StoreMetric(history, spec.metric, timestamp, value, bytes))
            return VmProviderError;
        points.remove_prefix(end + member_end.size());
    }
    return VmOk;
}

VmStatus GceMetric(const Target &target, std::string_view instance_id, const MetricSpec &spec,
                   VmUsageHistory &history) {
    const bool cpu = spec.metric == Metric::Cpu;
    const auto &window = history.window;
    const auto filter = R"(metric.type="compute.googleapis.com/instance/)" + std::string(spec.gce_name) +
        R"(" AND resource.type="gce_instance" AND resource.labels.instance_id=")" +
        std::string(instance_id) + R"(" AND resource.labels.project_id=")" + target.project +
        R"(" AND resource.labels.zone=")" + target.zone + '"';
    const auto url = "https://monitoring.googleapis.com/v3/projects/" + target.project +
        "/timeSeries?filter=" + EncodeQuery(filter) +
        "&interval.startTime=" + EncodeQuery(MetricTime(window.start_time)) +
        "&interval.endTime=" + EncodeQuery(MetricTime(window.end_time)) +
        "&aggregation.alignmentPeriod=" + std::to_string(window.bucket_seconds) +
        "s&aggregation.perSeriesAligner=" + (cpu ? "ALIGN_MEAN" : "ALIGN_SUM") +
        "&aggregation.crossSeriesReducer=" + (cpu ? "REDUCE_MEAN" : "REDUCE_SUM") +
        "&view=FULL&pageSize=" + std::to_string(VmMaxUsageSamples + 1);
    const auto response = GceRequest(target, url);
    if (const auto status = StatusOf(response, false); status != VmOk)
        return status;

    const auto doc = Parse(response);
    if (doc.HasParseError() || !doc.IsObject() || !Field(doc, "nextPageToken").empty() || doc.HasMember("executionErrors"))
        return VmProviderError;
    if (!doc.HasMember("timeSeries"))
        return VmOk;
    const auto &series = doc["timeSeries"];
    if (!series.IsArray() || series.Size() > 1)
        return VmProviderError;
    if (series.Empty())
        return VmOk;
    const auto &entry = series[0u];
    if (!entry.IsObject() || !entry.HasMember("points") || !entry["points"].IsArray())
        return VmProviderError;
    for (const auto &point : entry["points"].GetArray()) {
        if (!point.IsObject() || !point.HasMember("interval") || !point.HasMember("value") ||
            !point["value"].IsObject())
            return VmProviderError;
        u64 end{}, bytes{};
        if (!ParseMetricTime(Field(point["interval"], "endTime"), end))
            return VmProviderError;
        // The monitoring interval is start-exclusive. Aligned samples are labeled by bucket end.
        if (end == window.start_time)
            continue;
        if (end < window.start_time + window.bucket_seconds || end > window.end_time)
            return VmProviderError;
        const auto &value = point["value"];
        double percent{};
        if (cpu) {
            if (!value.HasMember("doubleValue") || !value["doubleValue"].IsNumber())
                return VmProviderError;
            percent = value["doubleValue"].GetDouble() * 100;
        } else if (!ParseNumber(Field(value, "int64Value"), bytes)) {
            return VmProviderError;
        }
        if (!StoreMetric(history, spec.metric, end - window.bucket_seconds, percent, bytes))
            return VmProviderError;
    }
    return VmOk;
}

} // namespace

VmStatus ResolveUsageWindow(VmUsageWindow &window) {
    if (!window.bucket_seconds)
        window.bucket_seconds = VmDefaultUsageBucketSeconds;
    const auto bucket = window.bucket_seconds;
    if (window.reserved || bucket > 3600 || bucket % VmDefaultUsageBucketSeconds ||
        static_cast<bool>(window.start_time) != static_cast<bool>(window.end_time))
        return VmInvalidArgument;

    u64 now{};
    if (!NetworkTime(now))
        return VmUnavailable;
    if (!window.end_time) {
        window.end_time = now - now % bucket;
        window.start_time = window.end_time - (3600 / bucket) * bucket;
    }

    constexpr u64 MaxAge = 63 * 24 * 60 * 60;
    if (window.end_time > now || window.end_time <= window.start_time ||
        now - window.start_time > MaxAge || window.start_time % bucket || window.end_time % bucket ||
        (window.end_time - window.start_time) / bucket > VmMaxUsageSamples)
        return VmInvalidArgument;
    return VmOk;
}

Reply ExecuteUsage(const Target &target, const wire::UsageRequest &request) {
    auto reply = WithStatus(VmOk);
    reply.usage = std::make_unique<VmUsageHistory>();
    auto &history = *reply.usage;
    history.window = request.window;
    history.sample_count = (history.window.end_time - history.window.start_time) / history.window.bucket_seconds;

    const bool aws = target.provider == cloud::Cloud::Aws;
    VmInfo identity{};
    if (!aws) {
        const auto instance = Execute(target, {VmGetInfo, 0, 0});
        if (instance.result.status != VmOk)
            return WithStatus(static_cast<VmStatus>(instance.result.status), instance.result.http_status);
        identity = instance.info;
        u64 id{};
        if (!ParseNumber(identity.instance_id, id))
            return WithStatus(VmProviderError);
    }

    const auto fetch = [&](const MetricSpec &spec) {
        return aws ? AwsMetric(target, spec, history) : GceMetric(target, identity.instance_id, spec, history);
    };
    if (request.action == VmGetCpuUsage) {
        reply.result.status = fetch(CpuMetric);
    } else {
        reply.result.status = fetch(ReceivedMetric);
        if (reply.result.status == VmOk)
            reply.result.status = fetch(SentMetric);
    }
    return reply;
}

Reply Execute(const Target &target, const wire::Request &request) {
    if (target.provider == cloud::Cloud::Aws) {
        switch (request.action) {
            case VmStart: return Ec2Lifecycle(target, true);
            case VmStop: return Ec2Lifecycle(target, false);
            case VmGetSerialOutput: return Ec2Console(target);
            case VmReboot: return Ec2Reboot(target);
            case VmGetState: return Ec2Describe(target);
            case VmGetInfo: return Ec2Describe(target, true);
            default: return WithStatus(VmInvalidArgument);
        }
    }

    const auto zone = "https://compute.googleapis.com/compute/v1/projects/" + target.project +
                      "/zones/" + target.zone;
    const auto url = zone + "/instances/" + target.instance;
    switch (request.action) {
        case VmStart:
        case VmStop:
        case VmReset: return GceLifecycle(target, zone, url, static_cast<VmAction>(request.action));
        case VmGetSerialOutput: return GceConsole(target, url, request);
        case VmGetState: return GceState(target, url);
        case VmGetInfo: return GceInfo(target, url);
        default: return WithStatus(VmInvalidArgument);
    }
}

} // namespace kumo::vm
