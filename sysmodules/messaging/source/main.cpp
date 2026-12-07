#include "credentials.hpp"
#include "config.hpp"
#include "publisher.hpp"
#include "subscriber.hpp"
#include "push_gateway.hpp"

#include <curl/curl.h>

#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <messaging/protocol.hpp>
#include <switch.h>

#include <algorithm>
#include <cstdio>
#include <memory>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[8 * 1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    svcExitProcess();
}
}

namespace {

using namespace kumo::ipc;
using namespace messaging;

enum class Direction { Input, Output };

struct Runtime {
    Config config;
    PublishWorker publish;
    Receiver receiver;
    PushGateway push{receiver};
};

Result Failure(Error error) {
    return MAKERESULT(ResultModule, static_cast<u32>(error));
}

class Root final : public ServiceObject {
  public:
    Root(Runtime &runtime, Direction direction) : runtime_(runtime), direction_(direction) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, Protocol, 0, 0,
                        [](Root &self, const NoData &, Protocol &out, Arguments<0, 0> &) -> Result {
                            const auto capabilities = self.direction_ == Direction::Output
                                ? CapabilityPublish : CapabilityPull | CapabilityPush;
                            out = {1, 0, capabilities, MaxAliasBytes};
                            return 0;
                        }>(static_cast<u32>(Command::GetProtocol)),
            MakeCommand<Root, NoData, NoData, 1, 0,
                        [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                            return self.Open(args);
                        }>(static_cast<u32>(Command::Open), {.buffers = BufferMode::Mapped, .normal_map_alias = true}),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    Result Open(Arguments<1, 0> &args) const {
        const auto input = args.In(0);
        if (!input.GetPointer() || !input.GetSize() || input.GetSize() > MaxAliasBytes)
            return Failure(Error::InvalidArgument);

        // Snapshot mapped input before validating or resolving it.
        const std::string alias(reinterpret_cast<const char *>(input.GetPointer()), input.GetSize());
        if (!ValidAlias(alias))
            return Failure(Error::InvalidArgument);

        if (direction_ == Direction::Output) {
            const auto publisher = std::ranges::find(runtime_.config.publishers, alias, &PublisherConfig::alias);
            if (publisher == runtime_.config.publishers.end())
                return Failure(Error::NotFound);
            auto object = OpenPublisher(*publisher, runtime_.publish);
            if (!object)
                return Failure(Error::Busy);
            args.ReturnObject(std::move(object));
            return 0;
        }

        const auto subscription = std::ranges::find(runtime_.config.subscriptions, alias, &SubscriptionConfig::alias);
        if (subscription == runtime_.config.subscriptions.end())
            return Failure(Error::NotFound);
        if (subscription->mode == DeliveryMode::Push) {
            if (!runtime_.config.push_enabled)
                return Failure(Error::Disabled);
            if (!runtime_.push.Ready())
                return Failure(Error::Unavailable);
        }
        ObjectRef object;
        const auto result = runtime_.receiver.Open(*subscription, object);
        if (R_SUCCEEDED(result))
            args.ReturnObject(std::move(object));
        return result;
    }

    Runtime &runtime_;
    Direction direction_;
};

void Log(std::string_view message) {
    svcOutputDebugString(message.data(), message.size());
}

bool LoadConfig(Config &config, std::string &invalid_alias, kumo::cloud::ConfigSettings &settings) {
    std::string text;
    return kumo::cloud::ReadFile("system:/messaging/config.json", MaxConfigBytes, text) &&
           ParseConfig(text, config, &invalid_alias, &settings) && LoadCredentials(config, invalid_alias);
}

} // namespace

int main() {
    if (R_FAILED(fsInitialize())) {
        Log("[messaging] filesystem initialization failed\n");
        return 1;
    }

    FsFileSystem system{};
    if (R_FAILED(fsOpenBisFileSystem(&system, FsBisPartitionId_System, ""))) {
        Log("[messaging] opening SYSTEM failed\n");
        return 1;
    }
    if (fsdevMountDevice("system", system) < 0) {
        Log("[messaging] mounting SYSTEM failed\n");
        return 1;
    }

    Runtime runtime;
    auto settings = kumo::cloud::MakeConfigSettings();
    std::string invalid_alias;
    const bool loaded = LoadConfig(runtime.config, invalid_alias, settings);
    fsdevUnmountDevice("system");
    fsExit();
    if (!loaded) {
        if (!settings.Error().empty())
            Log("[messaging] " + settings.Error() + "\n");
        else if (invalid_alias.empty())
            Log("[messaging] configuration unavailable or invalid\n");
        else
            Log("[messaging] configuration or credential invalid for " + invalid_alias + "\n");
        return 1;
    }

    const bool has_pull = std::ranges::any_of(runtime.config.subscriptions, [](const auto &subscription) {
        return subscription.mode == DeliveryMode::Pull;
    });
    const bool has_push = runtime.config.push_enabled &&
                          std::ranges::any_of(runtime.config.subscriptions, [](const auto &subscription) {
                              return subscription.mode == DeliveryMode::Push;
                          });
    const bool has_publish = !runtime.config.publishers.empty();
    if (((has_publish || has_pull || has_push) &&
         (R_FAILED(timeInitialize()) || R_FAILED(socketInitializeDefault()) ||
          curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)) ||
        (has_publish && R_FAILED(runtime.publish.Start())) ||
        ((has_pull || has_push) && R_FAILED(runtime.receiver.Start(runtime.config)))) {
        Log("[messaging] transport or worker initialization failed\n");
        return 1;
    }

    if (has_push && R_FAILED(runtime.push.Start(runtime.config)))
        Log("[messaging] push initialization failed\n");

    ObjectServer server({32, 32, 64});
    const ObjectServer::Service input{InputService, 12, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context), Direction::Input);
    }};
    const ObjectServer::Service output{OutputService, 12, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context), Direction::Output);
    }};
    if (R_FAILED(server.Register(input)) || R_FAILED(server.Register(output))) {
        Log("[messaging] service registration failed\n");
        return 1;
    }
    Log("[messaging] serving msg:in and msg:out\n");
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
