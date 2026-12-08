#include "management.hpp"

#include <curl/curl.h>

#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <messaging/protocol.hpp>
#include <switch.h>

#include <algorithm>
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

        std::scoped_lock lock(runtime_.registry_mutex);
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
        const auto result = runtime_.receiver.Open(alias, object);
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
    std::string diagnostic;
    if (!InitializeRuntime(runtime, diagnostic)) {
        Log("[messaging] " + diagnostic + "\n");
        return 1;
    }
    Receiver::Update initial;
    if (R_FAILED(timeInitialize()) || R_FAILED(socketInitializeDefault()) ||
        curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK || R_FAILED(runtime.publish.Start()) ||
        R_FAILED(runtime.receiver.Prepare(runtime.config, initial)) || R_FAILED(runtime.receiver.Start())) {
        Log("[messaging] transport or worker initialization failed\n");
        return 1;
    }
    runtime.receiver.Apply(initial);
    if (runtime.config.push_enabled) {
        if (R_FAILED(runtime.push.Start())) {
            Log("[messaging] push worker initialization failed\n");
            return 1;
        }
        if (R_FAILED(runtime.push.Prepare(runtime.config)))
            Log("[messaging] push authentication initialization failed\n");
        else
            runtime.push.SetRoutes(runtime.receiver.PushRoutes());
    }

    ObjectServer server({32, 32, 64});
    const ObjectServer::Service input{InputService, 12, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context), Direction::Input);
    }};
    const ObjectServer::Service output{OutputService, 12, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context), Direction::Output);
    }};
    const ObjectServer::Service management{ConfigService, 1, &runtime, [](void *context) {
        return OpenConfigRoot(*static_cast<Runtime *>(context));
    }};
    if (R_FAILED(server.Register(input)) || R_FAILED(server.Register(output)) ||
        R_FAILED(server.Register(management))) {
        Log("[messaging] service registration failed\n");
        return 1;
    }
    Log("[messaging] serving msg:in, msg:out and msg:cfg\n");
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
