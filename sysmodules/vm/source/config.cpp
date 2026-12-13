#include "registry.hpp"

#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <mutex>

namespace kumo::vm {
namespace {

using namespace cloud;
using namespace ipc;
using rapidjson::Document;
using wire::ConfigCommand;

bool ParseJson(std::string_view text, Document &doc) {
    return !text.empty() && text.size() <= VmMaxConfigBytes && text.find('\0') == text.npos &&
           !doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
               text.data(), text.size()).HasParseError();
}

bool Name(std::string_view value, size_t max) {
    return !value.empty() && value.size() <= max && AsciiLowerOrDigit(value.front()) &&
           AsciiLowerOrDigit(value.back()) && std::ranges::all_of(value, [](char ch) {
               return AsciiLowerOrDigit(ch) || ch == '-';
           });
}

bool ParseTarget(const Value &entry, Target &target) {
    if (!entry.IsObject() || !entry.HasMember("provider"))
        return false;
    const auto provider = AsString(entry["provider"]);
    if (provider == "aws") {
        if (!HasFields(entry, {"provider", "region", "instance_id", "actions"}, {"credential"}))
            return false;
        const auto region = AsString(entry["region"]);
        const auto id = AsString(entry["instance_id"]);
        if (!Name(region, 32) || !id.starts_with("i-") || (id.size() != 10 && id.size() != 19) ||
            !std::ranges::all_of(id.substr(2), [](char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            }))
            return false;
        target.provider = Cloud::Aws;
        target.region = region;
        target.instance = id;
    } else if (provider == "gcp") {
        if (!HasFields(entry, {"provider", "project", "zone", "instance", "actions"}, {"credential"}))
            return false;
        const auto project = AsString(entry["project"]);
        const auto zone = AsString(entry["zone"]);
        const auto id = AsString(entry["instance"]);
        if (!Name(project, 63) || !Name(zone, 63) || !Name(id, 63))
            return false;
        target.provider = Cloud::Gcp;
        target.project = project;
        target.zone = zone;
        target.instance = id;
    } else {
        return false;
    }

    const auto &actions = entry["actions"];
    if (!actions.IsArray() || actions.Empty() || actions.Size() > 8)
        return false;
    for (const auto &item : actions.GetArray()) {
        const auto action = AsString(item);
        unsigned bit;
        if (action == "start")
            bit = 1u << VmStart;
        else if (action == "stop")
            bit = 1u << VmStop;
        else if (action == "serial")
            bit = 1u << VmGetSerialOutput;
        else if (action == "state")
            bit = 1u << VmGetState;
        else if (action == "info")
            bit = 1u << VmGetInfo;
        else if (action == "cpu_usage")
            bit = 1u << VmGetCpuUsage;
        else if (action == "network_usage")
            bit = 1u << VmGetNetworkUsage;
        else if (action == "reboot" && target.provider == Cloud::Aws)
            bit = 1u << VmReboot;
        else if (action == "reset" && target.provider == Cloud::Gcp)
            bit = 1u << VmReset;
        else
            return false;
        if (target.actions & bit)
            return false;
        target.actions |= bit;
    }
    return true;
}

bool LoadIdentity(const CredentialConfig &source, Identity &identity) {
    switch (source.type) {
        case CredentialType::Ec2Instance:
        case CredentialType::GceInstance:
            return true;
        case CredentialType::AwsCredentialsFile:
            return LoadAwsCredentials(source.path, source.profile, identity.aws);
        case CredentialType::AwsSecretRef:
            return LoadAwsSecretCredential(source.alias, source.profile, identity.aws);
        case CredentialType::GcpSecretRef:
        case CredentialType::GcpServiceAccountFile: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (!loaded)
                return false;
            identity.google = std::make_unique<GoogleServiceAccountToken>(
                std::move(account), "https://www.googleapis.com/auth/compute "
                                    "https://www.googleapis.com/auth/monitoring.read");
            return true;
        }
    }
    return false;
}

bool ParseConfig(const Document &doc, std::vector<Target> &targets,
                 const std::vector<Target> &previous = {}) {
    if (!HasFields(doc, {"version", "instances"}, {"credentials"}) ||
        !doc["version"].IsUint() || doc["version"].GetUint() != 1 ||
        !doc["instances"].IsObject() || doc["instances"].MemberCount() > 64)
        return false;

    CredentialMap credentials;
    if (!ParseCredentialMap(doc, credentials))
        return false;
    std::set<std::string_view> aliases;
    for (const auto &member : doc["instances"].GetObject()) {
        const auto alias = AsString(member.name);
        Target target{};
        if (!ValidAlias(alias) || !aliases.insert(alias).second || !ParseTarget(member.value, target) ||
            !ResolveCredential(member.value, credentials, target.provider, target.credential, true))
            return false;
        target.alias = alias;
        const auto type = target.credential.type;
        if (type != CredentialType::Ec2Instance && type != CredentialType::GceInstance) {
            const auto old = std::ranges::find(previous, target.credential, &Target::credential);
            const auto loaded = std::ranges::find(targets, target.credential, &Target::credential);
            if (old != previous.end()) {
                target.identity = old->identity;
            } else if (loaded != targets.end()) {
                target.identity = loaded->identity;
            } else {
                target.identity = std::make_shared<Identity>();
                if (!LoadIdentity(target.credential, *target.identity))
                    return false;
            }
        }
        targets.push_back(std::move(target));
    }
    return true;
}

bool ReferencesCredential(const Document &config, std::string_view alias) {
    for (const auto &member : config["instances"].GetObject()) {
        const auto &entry = member.value;
        if (entry.HasMember("credential") && AsString(entry["credential"]) == alias)
            return true;
    }
    return false;
}

bool ValidateNewCredentials(const Document &next, const Document &previous) {
    if (!next.HasMember("credentials"))
        return true;
    for (const auto &member : next["credentials"].GetObject()) {
        if (previous.HasMember("credentials")) {
            const auto &old = previous["credentials"];
            const auto existing = old.FindMember(member.name);
            if (existing != old.MemberEnd() && existing->value == member.value)
                continue;
        }
        if (ReferencesCredential(next, AsString(member.name)))
            continue; // The referenced credential was already loaded by ParseConfig.

        CredentialConfig source;
        if (!ParseCredential(member.value, source))
            return false;
        Identity identity;
        if (source.type == CredentialType::AwsSecretRef && source.profile.empty()) {
            source.type = CredentialType::GcpSecretRef;
            if (LoadIdentity(source, identity))
                continue;
            source.type = CredentialType::AwsSecretRef;
            source.profile = "default";
        }
        if (!LoadIdentity(source, identity))
            return false;
    }
    return true;
}

VmStatus AddEntries(Document &config, const Document &fragment) {
    bool contains_entries = false;
    auto &allocator = config.GetAllocator();
    for (const char *key : {"credentials", "instances"}) {
        if (!fragment.HasMember(key))
            continue;
        const auto &entries = fragment[key];
        if (!entries.IsObject())
            return VmInvalidArgument;
        if (!config.HasMember(key))
            config.AddMember(rapidjson::StringRef(key), Value(rapidjson::kObjectType), allocator);
        auto &map = config[key];
        std::set<std::string_view> seen;
        for (const auto &member : entries.GetObject()) {
            if (!seen.insert(AsString(member.name)).second)
                return VmInvalidArgument;
            contains_entries = true;
            const auto existing = map.FindMember(member.name);
            if (existing == map.MemberEnd())
                map.AddMember(Value(member.name, allocator), Value(member.value, allocator), allocator);
            else if (existing->value != member.value)
                return VmAlreadyExists;
        }
    }
    return contains_entries ? VmOk : VmInvalidArgument;
}

bool RemoveEntry(Document &config, const char *map, std::string_view alias) {
    const Value key(rapidjson::StringRef(alias.data(), alias.size()));
    return config.HasMember(map) && config[map].RemoveMember(key);
}

} // namespace

bool Registry::Initialize() {
    std::string text;
    if (!file_.Read(VmMaxConfigBytes, text) || !ParseJson(text, saved_config_))
        return false;
    live_config_.CopyFrom(saved_config_, live_config_.GetAllocator());
    return MakeConfigSettings().Resolve(live_config_) && ParseConfig(live_config_, targets_);
}

bool Registry::Find(std::string_view alias, Target &out) const {
    std::scoped_lock lock(registry_mutex_);
    const auto target = std::ranges::find(targets_, alias, &Target::alias);
    if (target == targets_.end())
        return false;
    out = *target;
    return true;
}

VmStatus Registry::Mutate(ConfigCommand command, std::string_view input) {
    std::scoped_lock change(mutation_mutex_);
    const bool add = command == ConfigCommand::Add || command == ConfigCommand::AddPersistent;
    const bool persist = command == ConfigCommand::AddPersistent || command == ConfigCommand::RemoveInstancePersistent ||
                         command == ConfigCommand::RemoveCredentialPersistent;
    const bool credential = command == ConfigCommand::RemoveCredential ||
                            command == ConfigCommand::RemoveCredentialPersistent;

    Document live;
    live.CopyFrom(live_config_, live.GetAllocator());
    Document saved;
    if (persist)
        saved.CopyFrom(saved_config_, saved.GetAllocator());

    if (add) {
        Document fragment;
        if (!ParseJson(input, fragment) || !HasFields(fragment, {}, {"instances", "credentials"}))
            return VmInvalidArgument;
        Document resolved;
        resolved.CopyFrom(fragment, resolved.GetAllocator());
        if (!MakeConfigSettings().Resolve(resolved))
            return VmInvalidArgument;
        if (const auto status = AddEntries(live, resolved); status != VmOk)
            return status;
        if (persist) {
            if (const auto status = AddEntries(saved, fragment); status != VmOk)
                return status;
        }
    } else {
        if (!ValidAlias(input))
            return VmInvalidArgument;
        if (credential) {
            if (ReferencesCredential(live, input))
                return VmCredentialInUse;
            if (persist) {
                Document resolved;
                resolved.CopyFrom(saved, resolved.GetAllocator());
                if (!MakeConfigSettings().Resolve(resolved))
                    return VmInvalidArgument;
                if (ReferencesCredential(resolved, input))
                    return VmCredentialInUse;
            }
        }
        const char *map = credential ? "credentials" : "instances";
        if (persist && !RemoveEntry(saved, map, input))
            return VmNotFound;
        if (!RemoveEntry(live, map, input) && !persist)
            return VmNotFound;
    }

    std::vector<Target> next;
    if (!ParseConfig(live, next, targets_) || (add && !ValidateNewCredentials(live, live_config_)))
        return VmInvalidArgument;

    if (persist) {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer writer(buffer);
        saved.Accept(writer);
        Document resolved;
        resolved.CopyFrom(saved, resolved.GetAllocator());
        std::vector<Target> boot;
        // The saved candidate must work on its own after a restart.
        if (buffer.GetSize() > VmMaxConfigBytes || !MakeConfigSettings().Resolve(resolved) ||
            !ParseConfig(resolved, boot) || (add && !ValidateNewCredentials(resolved, live)))
            return VmInvalidArgument;

        const auto result = file_.Save({buffer.GetString(), buffer.GetSize()});
        if (result != ConfigFile::WriteResult::Saved)
            return result == ConfigFile::WriteResult::Uncertain ? VmOutcomeUnknown : VmUnavailable;
        saved_config_ = std::move(saved);
    }

    live_config_ = std::move(live);
    {
        std::scoped_lock lock(registry_mutex_);
        targets_.swap(next);
    }
    return VmOk;
}

class Registry::ConfigRoot final : public ServiceObject {
public:
    explicit ConfigRoot(Registry &registry) : registry_(registry) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override;

private:
    template <ConfigCommand Command>
    static constexpr auto MakeMutation() {
        constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};
        return MakeCommand<ConfigRoot, NoData, NoData, 1, 0,
            [](ConfigRoot &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                constexpr auto limit = Command == ConfigCommand::Add || Command == ConfigCommand::AddPersistent
                    ? VmMaxConfigBytes : VmMaxAliasBytes;
                const auto buffer = args.In(0);
                if (!buffer.GetPointer() || !buffer.GetSize() || limit < buffer.GetSize())
                    return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                const std::string input(reinterpret_cast<const char *>(buffer.GetPointer()), buffer.GetSize());
                const auto status = self.registry_.Mutate(Command, input);
                return VM_RESULT_FROM_STATUS(status);
            }>(static_cast<u32>(Command), mapped);
    }

    Registry &registry_;
};

bool Registry::ConfigRoot::Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) {
    static constexpr CommandTable commands({
        MakeMutation<ConfigCommand::Add>(),
        MakeMutation<ConfigCommand::AddPersistent>(),
        MakeMutation<ConfigCommand::RemoveInstance>(),
        MakeMutation<ConfigCommand::RemoveInstancePersistent>(),
        MakeMutation<ConfigCommand::RemoveCredential>(),
        MakeMutation<ConfigCommand::RemoveCredentialPersistent>(),
    });
    return commands.Dispatch(this, request, reply);
}

ipc::ObjectRef Registry::OpenConfigRoot() {
    return ipc::MakeObject<ConfigRoot>(*this);
}

} // namespace kumo::vm
