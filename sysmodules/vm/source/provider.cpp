#include "http.hpp"

#include <kumo/cloud/aws_query_signing.hpp>

#include <charconv>
#include <cstring>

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

HttpReply Ec2Query(const Target &target, const char *action, bool console = false) {
    cloud::AwsCredentials credentials;
    if (!GetAwsIdentity(target, credentials))
        return {};
    const auto host = "ec2." + target.region +
                      (target.region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
    const auto form = "Action=" + std::string(action) + "&Version=2016-11-15" +
                      (console ? "&InstanceId=" : "&InstanceId.1=") + target.instance;
    constexpr char ContentType[] = "application/x-www-form-urlencoded";
    char stamp[32];
    std::string authorization;
    if (!cloud::SignRegionalAwsPost(credentials, host, target.region, "ec2", ContentType, {}, form,
                                    stamp, authorization))
        return {};
    const auto auth = "Authorization: " + authorization;
    const auto date = "X-Amz-Date: " + std::string(stamp);
    const auto session = credentials.session_token.empty()
        ? std::string{} : "X-Amz-Security-Token: " + credentials.session_token;
    return Fetch("https://" + host + "/", &form,
                 {"Content-Type: application/x-www-form-urlencoded", auth.c_str(), date.c_str(), session.c_str()},
                 console ? SerialWireLimit : ControlLimit);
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

Reply Ec2State(const Target &target) {
    const auto response = Ec2Query(target, "DescribeInstances");
    const auto status = Ec2Status(response, false);
    if (status != VmOk)
        return WithStatus(status, response.status);

    const auto id = Scalar(response.body, "instanceId");
    if (id.empty() && (response.body.find("<reservationSet/>") != std::string::npos ||
                       response.body.find("<reservationSet />") != std::string::npos))
        return WithStatus(VmNotFound, response.status);

    const auto state = Scalar(Element(response.body, "instanceState"), "name");
    if (id != target.instance || state.empty())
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
        const auto state = Ec2State(target);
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

} // namespace

Reply Execute(const Target &target, const wire::Request &request) {
    if (target.provider == cloud::Cloud::Aws) {
        switch (request.action) {
            case VmStart: return Ec2Lifecycle(target, true);
            case VmStop: return Ec2Lifecycle(target, false);
            case VmGetSerialOutput: return Ec2Console(target);
            case VmReboot: return Ec2Reboot(target);
            case VmGetState: return Ec2State(target);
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
        default: return WithStatus(VmInvalidArgument);
    }
}

} // namespace kumo::vm
