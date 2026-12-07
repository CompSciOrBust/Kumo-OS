#include "core.hpp"
#include <cloud_metadata/protocol.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <switch.h>
#include <cstring>
#include <string>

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
using namespace cloud_metadata;
constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

Result Failure(Error e) {
    return MAKERESULT(ResultModule, static_cast<u32>(e));
}

void CopyOutput(const std::string &value, u32 extra, Output &out, OutBuffer buffer) {
    out.required_bytes = value.size();
    if (value.size() > buffer.GetSize()) {
        out.status = 1;
        return;
    }
    if (!value.empty())
        std::memcpy(buffer.GetPointer(), value.data(), value.size());
    out.bytes_written = value.size();
    out.extra = extra;
}

class Root final : public ServiceObject {
  public:
    explicit Root(Core *core) : core_(core) {}

    bool Dispatch(ConcurrentRequest &r, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, Protocol, 0, 0,
                        [](Root &, const NoData &, Protocol &out, Arguments<0, 0> &) -> Result {
                            out = {1, 1, CapabilityInstanceFields, 0};
                            return 0;
                        }>(0),
            MakeCommand<Root, FieldRequest, Output, 0, 1,
                        [](Root &self, const FieldRequest &in, Output &out, Arguments<0, 1> &args) -> Result {
                            if (in.reserved)
                                return Failure(Error::InvalidArgument);
                            std::string value;
                            auto e = self.core_->GetField(static_cast<Field>(in.field), value);
                            if (e != Error{})
                                return Failure(e);
                            CopyOutput(value, 0, out, args.Out(0));
                            return 0;
                        }>(1, mapped),
            MakeCommand<Root, NoData, ProviderReply, 0, 0,
                        [](Root &self, const NoData &, ProviderReply &out, Arguments<0, 0> &) -> Result {
                            out = self.core_->GetProvider();
                            return 0;
                        }>(3),
        });
        return commands.Dispatch(this, r, reply);
    }

  private:
    Core *core_;
};

class AuthRoot final : public ServiceObject {
  public:
    explicit AuthRoot(Core *core) : core_(core) {}

    bool Dispatch(ConcurrentRequest &r, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<AuthRoot, NoData, Protocol, 0, 0,
                        [](AuthRoot &, const NoData &, Protocol &out, Arguments<0, 0> &) -> Result {
                            out = {1, 0, CapabilityGcpAccessToken | CapabilityAwsCredentials, 0};
                            return 0;
                        }>(0),
            MakeCommand<AuthRoot, TokenRequest, Output, 0, 1,
                        [](AuthRoot &self, const TokenRequest &in, Output &out, Arguments<0, 1> &args) -> Result {
                            if (in.flags || in.reserved)
                                return Failure(Error::InvalidArgument);
                            std::string value;
                            u32 ttl = 0;
                            auto e = self.core_->GetToken(value, ttl);
                            if (e != Error{})
                                return Failure(e);
                            CopyOutput(value, ttl, out, args.Out(0));
                            return 0;
                        }>(2, mapped),
            MakeCommand<AuthRoot, TokenRequest, Output, 0, 1,
                        [](AuthRoot &self, const TokenRequest &in, Output &out, Arguments<0, 1> &args) -> Result {
                            if (in.flags || in.reserved)
                                return Failure(Error::InvalidArgument);
                            std::string value;
                            u32 ttl = 0;
                            auto e = self.core_->GetAwsCredentials(value, ttl);
                            if (e != Error{})
                                return Failure(e);
                            CopyOutput(value, ttl, out, args.Out(0));
                            return 0;
                        }>(4, mapped),
        });
        return commands.Dispatch(this, r, reply);
    }

  private:
    Core *core_;
};

class SettingsRoot final : public ServiceObject {
  public:
    explicit SettingsRoot(Core *core) : core_(core) {}

    bool Dispatch(ConcurrentRequest &r, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<SettingsRoot, NoData, Protocol, 0, 0,
                        [](SettingsRoot &, const NoData &, Protocol &out, Arguments<0, 0> &) -> Result {
                            out = {1, 0, CapabilityDeploymentSettings, 0};
                            return 0;
                        }>(0),
            MakeCommand<SettingsRoot, NoData, Output, 1, 1,
                        [](SettingsRoot &self, const NoData &, Output &out, Arguments<1, 1> &args) -> Result {
                            const auto input = args.In(0);
                            if (!input.GetPointer() || !input.GetSize() || (input.GetSize() > MaxSettingKeyBytes))
                                return Failure(Error::InvalidArgument);
                            const std::string key(reinterpret_cast<const char *>(input.GetPointer()),
                                                  input.GetSize());
                            std::string value;
                            const auto error = self.core_->GetSetting(key, value);
                            if (error != Error{})
                                return Failure(error);
                            CopyOutput(value, 0, out, args.Out(0));
                            return 0;
                        }>(1, mapped),
        });
        return commands.Dispatch(this, r, reply);
    }

  private:
    Core *core_;
};

void DetectionThread(void *arg) {
    auto *core = static_cast<Core *>(arg);
    unsigned delay = 1;
    while (true) {
        core->Detect();
        if (core->GetProvider().detection == u32(Detection::Detected))
            break;
        svcSleepThread(s64(delay) * 1000000000LL);
        delay = delay < 32 ? delay * 2 : 60;
    }
}
} // namespace

int main() {
    if (R_FAILED(socketInitializeDefault())) {
        constexpr char m[] = "[cloud_metadata] socket init failed\n";
        svcOutputDebugString(m, sizeof(m) - 1);
        return 1;
    }
    static Core core;
    static Thread thread;
    alignas(0x1000) static unsigned char stack[64 * 1024];
    if (R_FAILED(threadCreate(&thread, DetectionThread, &core, stack, sizeof(stack), 44, -2)) ||
        R_FAILED(threadStart(&thread))) {
        constexpr char m[] = "[cloud_metadata] thread failed\n";
        svcOutputDebugString(m, sizeof(m) - 1);
        return 1;
    }
    static ObjectServer server({80, 80, 64});
    if (R_FAILED(server.Register(
            {"cld:meta", 32, &core, [](void *p) { return MakeObject<Root>(static_cast<Core *>(p)); }})) ||
        R_FAILED(server.Register(
            {AuthServiceName, 32, &core, [](void *p) { return MakeObject<AuthRoot>(static_cast<Core *>(p)); }})) ||
        R_FAILED(server.Register(
            {SettingsServiceName, 16, &core, [](void *p) { return MakeObject<SettingsRoot>(static_cast<Core *>(p)); }}))) {
        constexpr char m[] = "[cloud_metadata] registration failed\n";
        svcOutputDebugString(m, sizeof(m) - 1);
        return 1;
    }
    constexpr char msg[] = "[cloud_metadata] serving cld:meta, cld:auth and cld:set\n";
    svcOutputDebugString(msg, sizeof(msg) - 1);
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
