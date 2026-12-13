#include "vm_provider.hpp"

#include "provider.hpp"
#include "provider_auth.hpp"

#include <kumo/cloud/credential_config.hpp>
#include <kumo/cloud/credential_file.hpp>

#include <algorithm>
#include <cstring>

namespace kumo::provision {
namespace {
using namespace kumo::cloud;
constexpr u64 Second = 1'000'000'000;
constexpr u64 PollLimit = 180 * Second;

template <size_t N>
std::string_view Field(const char (&field)[N]) {
    const auto size = strnlen(field, N);
    if (size == N || std::any_of(field + size, field + N, [](char c) { return c; }))
        return {};
    return {field, size};
}

template <size_t N>
bool Empty(const char (&field)[N]) {
    return std::ranges::all_of(field, [](char c) { return !c; });
}

template <size_t N>
void Store(char (&out)[N], std::string_view value) {
    std::fill_n(out, N, 0);
    std::memcpy(out, value.data(), value.size());
}

bool Hex(std::string_view text) {
    return std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

u64 Now() {
    return armTicksToNs(armGetSystemTick());
}

std::string_view Xml(std::string_view body, std::string_view tag) {
    const auto begin = "<" + std::string(tag) + ">";
    const auto last = "</" + std::string(tag) + ">";
    const auto pos = body.find(begin);
    if (pos == body.npos)
        return {};
    body.remove_prefix(pos + begin.size());
    const auto end = body.find(last);
    if (end == body.npos || body.find(begin) != body.npos)
        return {};
    return body.substr(0, end);
}

std::string_view Member(const rapidjson::Value &object, const char *key) {
    if (!object.IsObject())
        return {};
    const auto value = object.FindMember(key);
    return value == object.MemberEnd() ? std::string_view{} : AsString(value->value);
}

rapidjson::Document Parse(const bucket::HttpResponse &reply) {
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
        reply.body.data(), reply.body.size());
    return doc;
}

ProvisionVmResult Outcome(ProvisionStatus status, const ProvisionVmRef &ref, long http = 0) {
    return {static_cast<u32>(status), static_cast<u32>(http), ref};
}

ProvisionVmResult MutationFailure(long http, const ProvisionVmRef &ref) {
    if (http == 409 || http == 412)
        return Outcome(ProvisionConflict, ref, http);
    if (http >= 400 && http < 500 && http != 408)
        return Outcome(ProvisionRejected, ref, http);
    return Outcome(ProvisionOutcomeUnknown, ref, http);
}

bool Receive(bucket::HttpRequest &request, bucket::HttpResponse &reply) {
    request.timeout_seconds = 12;
    request.max_response = 128 * 1024;
    const bool received = bucket::HttpPerform(request, reply);
    for (auto &header : request.headers)
        EraseSecret(header);
    return received;
}

class Ec2 {
public:
    explicit Ec2(std::string region)
        : region_(std::move(region)), suffix_(region_.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com") {}

    ~Ec2() {
        EraseSecret(credentials_.secret_access_key);
        EraseSecret(credentials_.session_token);
    }

    bool Connect(const Config &config, std::string_view account) {
        const auto deadline = Now() + 20 * Second;
        do {
            EraseSecret(credentials_.secret_access_key);
            EraseSecret(credentials_.session_token);
            if (detail::AwsIdentity(config, credentials_)) {
                const auto actual = detail::AwsAccount(credentials_, region_, suffix_);
                if (!actual.empty())
                    return actual == account;
            }
            svcSleepThread(Second);
        } while (Now() < deadline);
        return false;
    }

    bool Query(std::string body, bucket::HttpResponse &reply) const {
        bucket::HttpRequest request;
        if (!detail::PrepareAwsPost(request, credentials_, "ec2." + region_ + suffix_, region_, "ec2",
                                    "application/x-www-form-urlencoded", {},
                                    "Version=2016-11-15&" + std::move(body)))
            return false;
        return Receive(request, reply);
    }

private:
    std::string region_, suffix_;
    AwsCredentials credentials_;
};

bool Ec2Missing(const bucket::HttpResponse &reply) {
    return reply.status == 400 && Xml(reply.body, "Code") == "InvalidInstanceID.NotFound";
}

ProvisionVmResult RunEc2(const Config &config, const VmIntent &intent, bool submitted,
                         VmCheckpoint state, VmProgress &progress) {
    const bool launch = intent.alias[0] != 0;
    if (!state.vm.provider)
        state.vm = intent.launch.target;
    auto &ref = state.vm;
    Ec2 client(ref.region);
    if (!client.Connect(config, ref.account))
        return Outcome(submitted ? ProvisionOutcomeUnknown : ProvisionRejected, ref);

    const auto token = RequestIdHex(intent.id);
    bucket::HttpResponse reply;
    if (!submitted) {
        if (!progress.MarkSubmitted())
            return Outcome(ProvisionOutcomeUnknown, ref);
        if (launch) {
            const auto query = "Action=RunInstances&MinCount=1&MaxCount=1&ClientToken=" + token +
                               "&LaunchTemplate.LaunchTemplateId=" + intent.launch.source +
                               "&LaunchTemplate.Version=" + intent.launch.version;
            if (client.Query(query, reply)) {
                if (reply.status == 200) {
                    const auto id = Xml(reply.body, "instanceId");
                    if (VmEc2Id(id, "i-")) {
                        Store(ref.instance, id);
                        if (!progress.SaveCheckpoint(state))
                            return Outcome(ProvisionOutcomeUnknown, ref, 200);
                    }
                } else if (reply.status >= 400 && reply.status < 500 && reply.status != 408) {
                    return MutationFailure(reply.status, ref);
                }
            }
        } else {
            if (client.Query("Action=TerminateInstances&InstanceId.1=" + std::string(ref.instance), reply)) {
                if (Ec2Missing(reply))
                    return Outcome(ProvisionDestroyed, ref, reply.status);
                if (reply.status >= 400 && reply.status < 500 && reply.status != 408)
                    return MutationFailure(reply.status, ref);
            }
        }
    }

    const auto deadline = Now() + PollLimit;
    do {
        const auto describe = ref.instance[0] ? "InstanceId.1=" + std::string(ref.instance)
            : "Filter.1.Name=client-token&Filter.1.Value.1=" + token;
        if (client.Query("Action=DescribeInstances&" + describe, reply)) {
            if (!launch && Ec2Missing(reply))
                return Outcome(ProvisionDestroyed, ref, reply.status);
            if (reply.status == 200) {
                const auto id = Xml(reply.body, "instanceId");
                const auto status = Xml(Xml(reply.body, "instanceState"), "name");
                if (VmEc2Id(id, "i-") && (!ref.instance[0] || id == ref.instance)) {
                    if (!ref.instance[0]) {
                        Store(ref.instance, id);
                        if (!progress.SaveCheckpoint(state))
                            return Outcome(ProvisionOutcomeUnknown, ref, 200);
                    }
                    if (launch && status == "running")
                        return Outcome(ProvisionCreated, ref, 200);
                    if (!launch && status == "terminated")
                        return Outcome(ProvisionDestroyed, ref, 200);
                    if (launch && (status == "shutting-down" || status == "terminated"))
                        return Outcome(ProvisionRejected, ref, 200);
                }
            }
        }
        svcSleepThread(2 * Second);
    } while (Now() < deadline);
    return Outcome(ProvisionOutcomeUnknown, ref, reply.status);
}

std::string Uuid(std::string_view hex) {
    return std::string(hex.substr(0, 8)) + '-' + std::string(hex.substr(8, 4)) + '-' +
           std::string(hex.substr(12, 4)) + '-' + std::string(hex.substr(16, 4)) + '-' +
           std::string(hex.substr(20));
}

bool GceRequest(const Config &config, std::string url, std::string method, bucket::HttpResponse &reply,
                std::string body = {}) {
    bucket::HttpRequest request{.url = std::move(url), .method = std::move(method), .body = std::move(body)};
    return detail::PrepareGoogleRequest(request, config) && Receive(request, reply);
}

bool OperationName(std::string_view name) {
    return !name.empty() && name.size() < sizeof(VmCheckpoint::operation) &&
           std::ranges::all_of(name, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; });
}

ProvisionVmResult RunGce(const Config &config, const VmIntent &intent, bool submitted,
                         VmCheckpoint state, VmProgress &progress) {
    const bool launch = intent.alias[0] != 0;
    if (!state.vm.provider)
        state.vm = intent.launch.target;
    auto &ref = state.vm;
    const auto token = RequestIdHex(intent.id);
    const auto base = "https://compute.googleapis.com/compute/v1/projects/" + std::string(ref.project) +
                      "/zones/" + ref.zone;
    const auto collection = base + "/instances";
    const auto instance = collection + '/' + ref.instance;
    const auto query = "?requestId=" + Uuid(token);
    bucket::HttpResponse reply;

    if (!submitted) {
        if (!launch) {
            if (!GceRequest(config, instance + "?fields=id", "GET", reply))
                return Outcome(ProvisionRejected, ref);
            if (reply.status == 404)
                return Outcome(ProvisionDestroyed, ref, 404);
            if (reply.status != 200)
                return Outcome(ProvisionRejected, ref, reply.status);
            if (Member(Parse(reply), "id") != ref.numeric_id)
                return Outcome(ProvisionConflict, ref, 200);
        }

        bucket::HttpRequest mutation;
        if (!detail::PrepareGoogleRequest(mutation, config))
            return Outcome(ProvisionRejected, ref);
        mutation.method = launch ? "POST" : "DELETE";
        mutation.url = (launch ? collection : instance) + query;
        if (launch) {
            mutation.url += "&sourceInstanceTemplate=" + std::string(intent.launch.source);
            mutation.body = "{\"name\":\"" + std::string(ref.instance) +
                            "\",\"labels\":{\"horizon-request-id\":\"" + token + "\"}}";
        }
        if (!progress.MarkSubmitted()) {
            for (auto &header : mutation.headers)
                EraseSecret(header);
            return Outcome(ProvisionOutcomeUnknown, ref);
        }
        if (Receive(mutation, reply)) {
            if (!launch && reply.status == 404)
                return Outcome(ProvisionDestroyed, ref, 404);
            if (reply.status == 200) {
                const auto doc = Parse(reply);
                if (Member(doc, "status") == "DONE" && doc.HasMember("error"))
                    return Outcome(ProvisionRejected, ref, 200);
                const auto op = Member(doc, "name");
                const auto target = Member(doc, "targetId");
                if (!launch && !target.empty() && target != ref.numeric_id)
                    return Outcome(ProvisionOutcomeUnknown, ref, 200);
                if (OperationName(op)) {
                    Store(state.operation, op);
                    if (launch && VmDigits(target, 20))
                        Store(ref.numeric_id, target);
                    if (!progress.SaveCheckpoint(state))
                        return Outcome(ProvisionOutcomeUnknown, ref, 200);
                }
            } else if (reply.status >= 400 && reply.status < 500 && reply.status != 408) {
                return MutationFailure(reply.status, ref);
            }
        }
    }

    const auto deadline = Now() + PollLimit;
    bool inspect = !state.operation[0];
    do {
        if (!inspect) {
            const auto op_url = base + "/operations/" + state.operation;
            if (GceRequest(config, op_url, "GET", reply)) {
                if (reply.status == 404)
                    inspect = true; // Completed operation records have limited retention.
                if (reply.status == 200) {
                    const auto doc = Parse(reply);
                    if (Member(doc, "status") == "DONE") {
                        if (doc.HasMember("error"))
                            return Outcome(ProvisionRejected, ref, 200);
                        inspect = true;
                    }
                }
            }
        }
        if (inspect && GceRequest(config, instance + "?fields=id,status,labels", "GET", reply)) {
            if (!launch && reply.status == 404)
                return Outcome(ProvisionDestroyed, ref, 404);
            if (reply.status == 200) {
                const auto doc = Parse(reply);
                const auto id = Member(doc, "id");
                if (!id.empty() && ref.numeric_id[0] && id != ref.numeric_id)
                    return Outcome(ProvisionConflict, ref, 200);
                if (launch && VmDigits(id, 20) && Member(doc, "status") == "RUNNING" &&
                    (ref.numeric_id[0] || (doc.HasMember("labels") &&
                                          Member(doc["labels"], "horizon-request-id") == token))) {
                    Store(ref.numeric_id, id);
                    return Outcome(ProvisionCreated, ref, 200);
                }
            }
        }
        svcSleepThread(2 * Second);
    } while (Now() < deadline);
    return Outcome(ProvisionOutcomeUnknown, ref, reply.status);
}
}

bool VmRegion(std::string_view value) {
    return value.size() >= 5 && value.size() < 32 && value.contains('-') &&
           AsciiLowerOrDigit(value.front()) && AsciiLowerOrDigit(value.back()) &&
           std::ranges::all_of(value, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; });
}

bool VmProject(std::string_view value) {
    return !value.empty() && value.size() < 64 && AsciiLowerOrDigit(value.front()) &&
           AsciiLowerOrDigit(value.back()) &&
           std::ranges::all_of(value, [](char c) { return AsciiLowerOrDigit(c) || c == '-'; });
}

bool VmGceName(std::string_view value) {
    return VmProject(value) && value.front() >= 'a' && value.front() <= 'z';
}

bool VmEc2Id(std::string_view value, std::string_view prefix) {
    return value.starts_with(prefix) && (value.size() == prefix.size() + 8 || value.size() == prefix.size() + 17) &&
           Hex(value.substr(prefix.size()));
}

bool VmDigits(std::string_view value, size_t limit) {
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; });
}

bool ValidVmRef(const ProvisionVmRef &ref) {
    if (ref.provider == ProvisionAws)
        return VmRegion(Field(ref.region)) && Field(ref.account).size() == 12 && VmDigits(Field(ref.account), 12) &&
               VmEc2Id(Field(ref.instance), "i-") && Empty(ref.project) && Empty(ref.zone) && Empty(ref.numeric_id);
    return ref.provider == ProvisionGcp && VmProject(Field(ref.project)) && VmRegion(Field(ref.zone)) &&
           VmGceName(Field(ref.instance)) && VmDigits(Field(ref.numeric_id), 20) &&
           Empty(ref.region) && Empty(ref.account);
}

ProvisionVmResult ExecuteVm(const Config &config, const VmIntent &intent, bool submitted,
                            const VmCheckpoint &checkpoint, VmProgress &progress) {
    return intent.launch.target.provider == ProvisionAws
        ? RunEc2(config, intent, submitted, checkpoint, progress)
        : RunGce(config, intent, submitted, checkpoint, progress);
}
}
