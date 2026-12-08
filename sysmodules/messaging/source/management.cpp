#include "management.hpp"
#include "credentials.hpp"

#include <kumo/cloud/config_settings.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace messaging {
namespace {
using namespace kumo::cloud;
using namespace kumo::ipc;
using rapidjson::Document;

constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

using Mutation = ConfigCommand;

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

Error Add(Document &target, const Document &fragment) {
    bool contains_entries = false;
    for (const char *key : {"credentials", "publishers", "subscriptions"}) {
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
    for (const char *key : {"publishers", "subscriptions"}) {
        if (!resolved.HasMember(key))
            continue;
        for (const auto &member : resolved[key].GetObject()) {
            const auto &entry = member.value;
            if (entry.HasMember("credential") && AsString(entry["credential"]) == alias)
                return true;
        }
    }
    return false;
}

bool Loadable(const Document &resolved, const Document &previous) {
    if (!resolved.HasMember("credentials"))
        return true;
    for (const auto &member : resolved["credentials"].GetObject()) {
        if (previous.HasMember("credentials")) {
            const auto old = previous["credentials"].FindMember(member.name);
            if (old != previous["credentials"].MemberEnd() && old->value == member.value)
                continue;
        }
        CredentialConfig credential;
        if (!ParseCredential(member.value, credential) || !ValidateCredentialSource(credential))
            return false;
    }
    return true;
}

Error Mutate(Runtime &runtime, Mutation operation, std::string_view input) {
    std::scoped_lock change(runtime.mutation_mutex);
    const bool add = operation == Mutation::Add || operation == Mutation::AddPersistent;
    const bool persist = operation == Mutation::AddPersistent || operation == Mutation::RemovePublisherPersistent ||
                         operation == Mutation::RemoveSubscriptionPersistent ||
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
        if (!ParseJson(input, fragment) || !HasFields(fragment, {}, {"credentials", "publishers", "subscriptions"}))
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
        if (!kumo::cloud::ValidAlias(input))
            return Error::InvalidArgument;
        const bool publisher = operation == Mutation::RemovePublisher || operation == Mutation::RemovePublisherPersistent;
        const char *map = credential ? "credentials" : publisher ? "publishers" : "subscriptions";
        if (credential) {
            if (References(live, input))
                return Error::InUse;
            if (persist) {
                Document resolved;
                resolved.CopyFrom(saved, resolved.GetAllocator());
                auto settings = MakeConfigSettings();
                if (!settings.Resolve(resolved))
                    return Error::InvalidArgument;
                if (References(resolved, input))
                    return Error::InUse;
            }
        }
        const Value alias(rapidjson::StringRef(input.data(), input.size()));
        if (persist && (!saved.HasMember(map) || !saved[map].RemoveMember(alias)))
            return Error::NotFound;
        if ((!live.HasMember(map) || !live[map].RemoveMember(alias)) && !persist)
            return Error::NotFound;
    }

    Config next;
    std::string invalid_alias;
    if (!ParseConfigDocument(live, next, &invalid_alias) ||
        (add && !Loadable(live, runtime.live_config)) ||
        !LoadCredentials(next, invalid_alias, &runtime.config))
        return Error::InvalidArgument;

    std::string text;
    if (persist) {
        text = Encode(saved);
        Document resolved;
        resolved.CopyFrom(saved, resolved.GetAllocator());
        auto settings = MakeConfigSettings();
        Config boot;
        if (text.size() > MaxConfigBytes || !settings.Resolve(resolved) ||
            !ParseConfigDocument(resolved, boot, &invalid_alias) ||
            (add && !Loadable(resolved, live)) || !LoadCredentials(boot, invalid_alias))
            return Error::InvalidArgument;
    }

    Receiver::Update update;
    if (R_FAILED(runtime.receiver.Prepare(next, update)) || R_FAILED(runtime.push.Prepare(next)))
        return Error::Unavailable;
    if (persist) {
        const auto written = runtime.file.Save(text);
        if (written != ConfigFile::WriteResult::Saved)
            return written == ConfigFile::WriteResult::Uncertain ? Error::OutcomeUnknown : Error::Internal;
        runtime.saved_config = std::move(saved);
    }

    runtime.live_config = std::move(live);
    {
        std::scoped_lock registry(runtime.registry_mutex);
        runtime.receiver.Apply(update);
        runtime.push.SetRoutes(runtime.receiver.PushRoutes());
        std::swap(runtime.config, next);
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
                    ? MaxConfigBytes : MaxAliasBytes;
                if (!buffer.GetPointer() || !buffer.GetSize() || maximum < buffer.GetSize())
                    return MAKERESULT(ResultModule, static_cast<u32>(Error::InvalidArgument));
                const std::string input(reinterpret_cast<const char *>(buffer.GetPointer()), buffer.GetSize());
                const auto error = Mutate(*self.runtime_, Operation, input);
                return error == Error::Ok ? 0 : MAKERESULT(ResultModule, static_cast<u32>(error));
            }>(static_cast<u32>(Operation), mapped);
    }

    Runtime *runtime_;
};

bool ConfigRoot::Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) {
    static constexpr CommandTable commands({
        MakeMutation<Mutation::Add>(),
        MakeMutation<Mutation::AddPersistent>(),
        MakeMutation<Mutation::RemovePublisher>(),
        MakeMutation<Mutation::RemoveSubscription>(),
        MakeMutation<Mutation::RemovePublisherPersistent>(),
        MakeMutation<Mutation::RemoveSubscriptionPersistent>(),
        MakeMutation<Mutation::RemoveCredential>(),
        MakeMutation<Mutation::RemoveCredentialPersistent>(),
    });
    return commands.Dispatch(this, request, reply);
}


} // namespace

bool InitializeRuntime(Runtime &runtime, std::string &diagnostic) {
    std::string text;
    if (!runtime.file.Read(MaxConfigBytes, text) || !ParseJson(text, runtime.saved_config)) {
        diagnostic = "configuration unavailable or invalid";
        return false;
    }

    runtime.live_config.CopyFrom(runtime.saved_config, runtime.live_config.GetAllocator());
    auto settings = MakeConfigSettings();
    if (!settings.Resolve(runtime.live_config)) {
        diagnostic = settings.Error();
        return false;
    }

    std::string alias;
    if (!ParseConfigDocument(runtime.live_config, runtime.config, &alias) ||
        !LoadCredentials(runtime.config, alias)) {
        diagnostic = alias.empty() ? "configuration unavailable or invalid" :
                                     "configuration or credential invalid for " + alias;
        return false;
    }
    return true;
}

ObjectRef OpenConfigRoot(Runtime &runtime) {
    return MakeObject<ConfigRoot>(&runtime);
}

} // namespace messaging
