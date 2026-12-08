#include "server.hpp"
#include "s3_backend.hpp"

#include <bucket/protocol.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud/credential_secret.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <cerrno>
#include <cstdio>

namespace bucket {
namespace {
using namespace kumo::cloud;
using namespace kumo::ipc;
using rapidjson::Document;

constexpr char ConfigPath[] = "system:/bucket/config.json";
constexpr char BackupPath[] = "system:/bucket/config.bak";
constexpr char StagePath[] = "system:/bucket/config.tmp";
constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

using Mutation = wire::ConfigCommand;

bool ParseJson(std::string_view text, Document &doc) {
    return !text.empty() && text.size() <= MaxConfigBytes && text.find('\0') == text.npos &&
           !doc.Parse<rapidjson::kParseValidateEncodingFlag | rapidjson::kParseIterativeFlag>(
               text.data(), text.size()).HasParseError();
}

std::string Encode(const Document &doc) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer writer(buffer);
    doc.Accept(writer);
    return {buffer.GetString(), buffer.GetSize()};
}

std::unique_ptr<gcs::Backend> MakeBackend(const CredentialConfig &source, const std::string &region) {
    switch (source.type) {
        case CredentialType::Ec2Instance:
            return std::make_unique<s3::Backend>(region);
        case CredentialType::GceInstance:
            return std::make_unique<gcs::Backend>();
        case CredentialType::AwsCredentialsFile:
        case CredentialType::AwsSecretRef: {
            AwsCredentials keys;
            const bool loaded = source.type == CredentialType::AwsSecretRef
                ? LoadAwsSecretCredential(source.alias, source.profile, keys)
                : LoadAwsCredentials(source.path, source.profile, keys);
            if (loaded)
                return std::make_unique<s3::Backend>(region, std::move(keys));
            break;
        }
        case CredentialType::GcpServiceAccountFile:
        case CredentialType::GcpSecretRef: {
            ServiceAccount account;
            const bool loaded = source.type == CredentialType::GcpSecretRef
                ? LoadGoogleSecretCredential(source.alias, account)
                : LoadGoogleServiceAccount(source.path, account);
            if (loaded)
                return std::make_unique<gcs::Backend>(std::move(account));
            break;
        }
    }
    return {};
}

bool Prepare(Config &next, std::vector<std::shared_ptr<RuntimeCredential>> &credentials,
             const Runtime *reuse = nullptr, std::string *invalid_alias = nullptr) {
    for (auto &entry : next.buckets) {
        const auto matches = [&](const BucketConfig &other) {
            return other.credential == entry.credential && other.region == entry.region;
        };
        const auto prior = std::find_if(next.buckets.data(), &entry, matches);
        if (prior != &entry) {
            entry.backend = prior->backend;
            continue;
        }
        std::shared_ptr<RuntimeCredential> credential;
        if (reuse) {
            const auto &previous = reuse->config.buckets;
            const auto old = std::find_if(previous.begin(), previous.end(), matches);
            if (old != previous.end())
                credential = reuse->credentials[old->backend];
        }
        if (!credential) {
            auto backend = MakeBackend(entry.credential, entry.region);
            if (!backend) {
                if (invalid_alias)
                    *invalid_alias = entry.name;
                return false;
            }
            credential = std::make_shared<RuntimeCredential>();
            credential->backend = std::move(backend);
        }
        entry.backend = credentials.size();
        credentials.push_back(std::move(credential));
    }
    return true;
}

bool Loadable(CredentialConfig source) {
    if (source.type != CredentialType::AwsSecretRef)
        return MakeBackend(source, {}) != nullptr;
    // A secret reference without a profile can be used by either provider.
    if (source.profile.empty()) {
        source.type = CredentialType::GcpSecretRef;
        if (MakeBackend(source, {}))
            return true;
        source.type = CredentialType::AwsSecretRef;
        source.profile = "default";
    }
    return MakeBackend(source, {}) != nullptr;
}

bool ValidateNewCredentials(const Document &resolved, const Document &previous) {
    if (!resolved.HasMember("credentials"))
        return true;
    for (const auto &member : resolved["credentials"].GetObject()) {
        if (previous.HasMember("credentials")) {
            const auto old = previous["credentials"].FindMember(member.name);
            if (old != previous["credentials"].MemberEnd() && old->value == member.value)
                continue;
        }
        CredentialConfig credential;
        if (!ParseCredential(member.value, credential) || !Loadable(std::move(credential)))
            return false;
    }
    return true;
}

Error Add(Document &target, const Document &fragment) {
    bool contains_entries = false;
    for (const char *key : {"credentials", "buckets"}) {
        if (!fragment.HasMember(key))
            continue;
        const auto &entries = fragment[key];
        if (!entries.IsObject())
            return Error::InvalidArgument;
        auto &allocator = target.GetAllocator();
        if (!target.HasMember(key))
            target.AddMember(rapidjson::StringRef(key), Value(rapidjson::kObjectType), allocator);
        auto &map = target[key];
        std::set<std::string_view> seen;
        for (const auto &member : entries.GetObject()) {
            if (!seen.insert(AsString(member.name)).second)
                return Error::InvalidArgument;
            contains_entries = true;
            const auto existing = map.FindMember(member.name);
            if (existing != map.MemberEnd()) {
                if (existing->value != member.value)
                    return Error::AlreadyExists;
                continue;
            }
            map.AddMember(Value(member.name, allocator), Value(member.value, allocator), allocator);
        }
    }
    return contains_entries ? Error::Ok : Error::InvalidArgument;
}

bool References(const Document &resolved, std::string_view alias) {
    for (const auto &member : resolved["buckets"].GetObject()) {
        const auto &entry = member.value;
        if (entry.HasMember("credential") && AsString(entry["credential"]) == alias)
            return true;
    }
    return false;
}

bool ReadConfig(std::string &text) {
    FILE *file = std::fopen(ConfigPath, "rb");
    if (!file && errno == ENOENT)
        return ReadFile(BackupPath, MaxConfigBytes, text);
    if (!file)
        return false;
    std::fclose(file);
    return ReadFile(ConfigPath, MaxConfigBytes, text);
}

Error SaveConfig(Runtime &runtime, const std::string &text) {
    if (runtime.save_uncertain)
        return Error::OutcomeUnknown;

    FILE *file = std::fopen(StagePath, "wb");
    if (!file)
        return Error::Internal;
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (std::fclose(file) || !written || R_FAILED(fsdevCommitDevice("system")))
        return Error::Internal;

    // Retain the previous config across the gap between FAT renames.
    FILE *current = std::fopen(ConfigPath, "rb");
    if (current) {
        std::fclose(current);
        if ((std::remove(BackupPath) && errno != ENOENT) || std::rename(ConfigPath, BackupPath))
            return Error::Internal;
    } else if (errno != ENOENT) {
        return Error::Internal;
    }

    if (std::rename(StagePath, ConfigPath))
        return Error::Internal; // Boot can still read the previous config from BackupPath.
    if (R_FAILED(fsdevCommitDevice("system"))) {
        runtime.save_uncertain = true;
        return Error::OutcomeUnknown;
    }
    return Error::Ok;
}

Error Mutate(Runtime &runtime, Mutation operation, std::string_view input) {
    std::scoped_lock change(runtime.mutation_mutex);
    const bool add = operation == Mutation::Add || operation == Mutation::AddPersistent;
    const bool persist = operation == Mutation::AddPersistent || operation == Mutation::RemoveBucketPersistent ||
                         operation == Mutation::RemoveCredentialPersistent;
    const bool credential = operation == Mutation::RemoveCredential ||
                            operation == Mutation::RemoveCredentialPersistent;

    Document live;
    live.CopyFrom(runtime.live_config, live.GetAllocator());
    Document saved;
    if (persist)
        saved.CopyFrom(runtime.saved_config, saved.GetAllocator());

    if (add) {
        Document fragment;
        if (!ParseJson(input, fragment) || !HasFields(fragment, {}, {"credentials", "buckets"}))
            return Error::InvalidArgument;
        auto settings = MakeConfigSettings();
        Document resolved;
        resolved.CopyFrom(fragment, resolved.GetAllocator());
        if (!settings.Resolve(resolved))
            return Error::InvalidArgument;
        if (const auto error = Add(live, resolved); error != Error::Ok)
            return error;
        if (persist) {
            if (const auto error = Add(saved, fragment); error != Error::Ok)
                return error;
        }
    } else {
        if (!ValidAlias(input))
            return Error::InvalidArgument;
        const char *map = credential ? "credentials" : "buckets";
        if (credential) {
            if (References(live, input))
                return Error::PreconditionFailed;
            if (persist) {
                Document resolved;
                resolved.CopyFrom(saved, resolved.GetAllocator());
                auto settings = MakeConfigSettings();
                if (!settings.Resolve(resolved))
                    return Error::InvalidArgument;
                if (References(resolved, input))
                    return Error::PreconditionFailed;
            }
        }
        const Value alias(rapidjson::StringRef(input.data(), input.size()));
        if (persist && (!saved.HasMember(map) || !saved[map].RemoveMember(alias)))
            return Error::NotFound;
        if ((!live.HasMember(map) || !live[map].RemoveMember(alias)) && !persist)
            return Error::NotFound;
    }

    Config next;
    if (!ParseConfigDocument(live, next))
        return Error::InvalidArgument;
    if (add && !ValidateNewCredentials(live, runtime.live_config))
        return Error::InvalidArgument;
    std::vector<std::shared_ptr<RuntimeCredential>> credentials;
    if (!Prepare(next, credentials, &runtime))
        return Error::InvalidArgument;

    if (persist) {
        const auto text = Encode(saved);
        Document resolved;
        resolved.CopyFrom(saved, resolved.GetAllocator());
        Config boot;
        auto settings = MakeConfigSettings();
        if (text.size() > MaxConfigBytes || !settings.Resolve(resolved) ||
            !ParseConfigDocument(resolved, boot) || (add && !ValidateNewCredentials(resolved, live)))
            return Error::InvalidArgument;
        // Resolve the saved candidate independently, since it cannot use runtime-only credentials.
        std::vector<std::shared_ptr<RuntimeCredential>> boot_credentials;
        if (!Prepare(boot, boot_credentials))
            return Error::InvalidArgument;
        if (const auto error = SaveConfig(runtime, text); error != Error::Ok)
            return error;
        runtime.saved_config = std::move(saved);
    }

    runtime.live_config = std::move(live);
    {
        std::scoped_lock registry(runtime.registry_mutex);
        std::swap(runtime.config, next);
        runtime.credentials.swap(credentials);
    }
    return Error::Ok;
}

class ConfigRoot final : public ServiceObject {
  public:
    explicit ConfigRoot(Runtime *runtime) : runtime_(runtime) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override;

  private:
    template <Mutation Operation>
    static constexpr auto MakeMutation() {
        return MakeCommand<ConfigRoot, NoData, NoData, 1, 0,
            [](ConfigRoot &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                const auto buffer = args.In(0);
                constexpr auto maximum = Operation == Mutation::Add || Operation == Mutation::AddPersistent
                    ? MaxConfigBytes : MaxLogicalName;
                if (!buffer.GetPointer() || !buffer.GetSize() || maximum < buffer.GetSize())
                    return MAKERESULT(491, static_cast<u32>(Error::InvalidArgument));
                const std::string input(reinterpret_cast<const char *>(buffer.GetPointer()), buffer.GetSize());
                const auto error = Mutate(*self.runtime_, Operation, input);
                return error == Error::Ok ? 0 : MAKERESULT(491, static_cast<u32>(error));
            }>(static_cast<u32>(Operation), mapped);
    }

    Runtime *runtime_;
};

bool ConfigRoot::Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) {
    static constexpr CommandTable commands({
        MakeMutation<Mutation::Add>(),
        MakeMutation<Mutation::AddPersistent>(),
        MakeMutation<Mutation::RemoveBucket>(),
        MakeMutation<Mutation::RemoveBucketPersistent>(),
        MakeMutation<Mutation::RemoveCredential>(),
        MakeMutation<Mutation::RemoveCredentialPersistent>(),
    });
    return commands.Dispatch(this, request, reply);
}


} // namespace

bool InitializeRuntime(Runtime &runtime, std::string &diagnostic) {
    std::string text;
    if (!ReadConfig(text) || !ParseJson(text, runtime.saved_config)) {
        diagnostic = "configuration unavailable or invalid";
        return false;
    }

    runtime.live_config.CopyFrom(runtime.saved_config, runtime.live_config.GetAllocator());
    auto settings = MakeConfigSettings();
    if (!settings.Resolve(runtime.live_config)) {
        diagnostic = settings.Error();
        return false;
    }

    Config config;
    std::string alias;
    if (!ParseConfigDocument(runtime.live_config, config, &alias)) {
        diagnostic = alias.empty() ? "configuration unavailable or invalid" : "configuration invalid for " + alias;
        return false;
    }
    if (!Prepare(config, runtime.credentials, nullptr, &alias)) {
        diagnostic = "credential unavailable or invalid for " + alias;
        return false;
    }
    runtime.config = std::move(config);
    return true;
}

ObjectRef OpenConfigRoot(Runtime *runtime) {
    return MakeObject<ConfigRoot>(runtime);
}
} // namespace bucket
