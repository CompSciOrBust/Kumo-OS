#include "provider.hpp"

#include <curl/curl.h>
#include <kumo/cloud/credential_file.hpp>
#include <kumo/cloud/config_settings.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <switch.h>

#include <array>
#include <cstring>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[16 * 1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}

namespace {
using namespace secrets;
using namespace kumo::ipc;

constexpr u64 Second = 1'000'000'000;
constexpr u64 QueueLifetime = 15 * Second;
constexpr u64 ResultLifetime = 15 * Second;
constexpr std::size_t MaxPerProcess = 2;
constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

Result Failure(Status status) { return MAKERESULT(ResultModule, static_cast<u32>(status)); }

u64 Now() { return armTicksToNs(armGetSystemTick()); }

class Operation;

class Workers {
  public:
    ~Workers();
    Result Start();
    bool Submit(Operation &operation, u64 pid, const Resource &resource);
    void Close(Operation &operation);
    ReadReply GetResult(Operation &operation, OutBuffer output);

  private:
    enum class State { Free, Queued, Running, Ready };
    struct Slot {
        State state = State::Free;
        Operation *operation = nullptr;
        const Resource *resource = nullptr;
        u64 pid = 0;
        u64 submitted = 0;
        u64 expires = 0;
        ValueResult result;
    };

    void Run();
    void Expire(u64 now);
    void Release(Slot &slot, Status terminal);
    Slot *Find(Operation &operation);

    std::array<Slot, 16> slots_{};
    std::map<u64, std::size_t> open_by_process_;
    std::array<Thread, 4> threads_{};
    std::size_t started_ = 0;
    kumo::Mutex mutex_;
    CondVar wake_{};
    bool stopping_ = false;
};

class Operation final : public ServiceObject {
  public:
    explicit Operation(Workers &workers) : workers_(workers) {}

    ~Operation() override {
        workers_.Close(*this);
        if (eventActive(&event_))
            eventClose(&event_);
    }

    Result CreateEvent() { return eventCreate(&event_, false); }
    Handle ReadEvent() const { return event_.revent; }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Operation, NoData, ReadReply, 0, 1,
                        [](Operation &self, const NoData &, ReadReply &out, Arguments<0, 1> &args) -> Result {
                            out = self.workers_.GetResult(self, args.Out(0));
                            return 0;
                        }>(static_cast<u32>(OperationCommand::GetResult), Mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    friend class Workers;
    Workers &workers_;
    Event event_{};
    Status terminal_ = Status::Expired;
    u64 pid_ = 0;
};

Workers::~Workers() {
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeAll(&wake_);
    }
    for (std::size_t i = 0; i < started_; ++i) {
        threadWaitForExit(&threads_[i]);
        threadClose(&threads_[i]);
    }
}

Result Workers::Start() {
    for (auto &thread : threads_) {
        Result result = threadCreate(&thread, [](void *context) {
            static_cast<Workers *>(context)->Run();
        }, this, nullptr, 64 * 1024, 44, -2);
        if (R_FAILED(result))
            return result;
        result = threadStart(&thread);
        if (R_FAILED(result)) {
            threadClose(&thread);
            return result;
        }
        ++started_;
    }
    return 0;
}

void Workers::Release(Slot &slot, Status terminal) {
    if (slot.operation)
        slot.operation->terminal_ = terminal;
    // Destroy the payload allocation after clearing its contents.
    ValueResult discarded;
    discarded.bytes.swap(slot.result.bytes);
    slot.state = State::Free;
    slot.operation = nullptr;
}

void Workers::Expire(u64 now) {
    for (auto &slot : slots_) {
        if ((slot.state == State::Ready || slot.state == State::Queued) && now >= slot.expires) {
            if (slot.state == State::Queued)
                eventFire(&slot.operation->event_);
            Release(slot, Status::Expired);
        }
    }
}

bool Workers::Submit(Operation &operation, u64 pid, const Resource &resource) {
    std::scoped_lock lock(mutex_);
    const auto now = Now();
    Expire(now);
    Slot *free = nullptr;
    const auto open = open_by_process_.find(pid);
    std::size_t owned = open == open_by_process_.end() ? 0 : open->second;
    for (auto &slot : slots_) {
        if (slot.state == State::Free) {
            if (!free)
                free = &slot;
        } else if (slot.pid == pid && !slot.operation) {
            ++owned;
        }
    }
    if (!free || owned >= MaxPerProcess || stopping_)
        return false;
    ++open_by_process_[pid];
    operation.pid_ = pid;
    free->state = State::Queued;
    free->operation = &operation;
    free->resource = &resource;
    free->pid = pid;
    free->submitted = now;
    free->expires = now + QueueLifetime;
    condvarWakeOne(&wake_);
    return true;
}

Workers::Slot *Workers::Find(Operation &operation) {
    const auto slot = std::ranges::find(slots_, &operation, &Slot::operation);
    return slot == slots_.end() ? nullptr : &*slot;
}

void Workers::Close(Operation &operation) {
    std::scoped_lock lock(mutex_);
    if (operation.pid_) {
        const auto open = open_by_process_.find(operation.pid_);
        if (!--open->second)
            open_by_process_.erase(open);
    }
    if (auto *slot = Find(operation)) {
        // Running work keeps its admission credit until its worker returns.
        if (slot->state == State::Running)
            slot->operation = nullptr;
        else
            Release(*slot, Status::Expired);
    }
}

ReadReply Workers::GetResult(Operation &operation, OutBuffer output) {
    std::scoped_lock lock(mutex_);
    Expire(Now());
    auto *slot = Find(operation);
    if (!slot)
        return {operation.terminal_, 0};
    if (slot->state != State::Ready)
        return {Status::Pending, 0};
    const auto status = slot->result.status;
    const auto size = static_cast<u32>(slot->result.bytes.size());
    if (status == Status::Ok && size) {
        if (!output.GetPointer() || output.GetSize() < size)
            return {Status::BufferTooSmall, size};
        std::memcpy(output.GetPointer(), slot->result.bytes.data(), size);
    }
    Release(*slot, Status::Consumed);
    return {status, status == Status::Ok ? size : 0};
}

void Workers::Run() {
    for (;;) {
        Slot *selected = nullptr;
        {
            std::unique_lock lock(mutex_);
            while (!stopping_ && !selected) {
                Expire(Now());
                for (auto &slot : slots_)
                    if (slot.state == State::Queued && (!selected || slot.submitted < selected->submitted))
                        selected = &slot;
                if (!selected)
                    condvarWaitTimeout(&wake_, mutex_.native_handle(), Second);
            }
            if (stopping_)
                return;
            selected->state = State::Running;
        }

        ValueResult result;
        Retrieve(*selected->resource, result);
        std::scoped_lock lock(mutex_);
        if (!selected->operation) {
            Release(*selected, Status::Expired);
            continue;
        }
        selected->state = State::Ready;
        selected->expires = Now() + ResultLifetime;
        selected->result.status = result.status;
        if (result.status == Status::Ok)
            selected->result.bytes.swap(result.bytes);
        eventFire(&selected->operation->event_);
    }
}

struct Runtime {
    Config config;
    Workers workers;
};

class Root final : public ServiceObject {
  public:
    explicit Root(Runtime &runtime) : runtime_(runtime) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, Protocol, 0, 0,
                        [](Root &, const NoData &, Protocol &out, Arguments<0, 0> &) -> Result {
                            out = {1, 0, MaxAliasBytes, MaxValueBytes};
                            return 0;
                        }>(static_cast<u32>(RootCommand::GetProtocol)),
            MakeCommand<Root, NoData, NoData, 1, 0,
                        [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                            return self.BeginGet(args);
                        }>(static_cast<u32>(RootCommand::BeginGet),
                           {.pid = true, .buffers = BufferMode::Mapped, .normal_map_alias = true}),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    Result BeginGet(Arguments<1, 0> &args) {
        const auto input = args.In(0);
        const auto pid = args.Pid().GetValue();
        if (!pid || !input.GetPointer() || !input.GetSize() || input.GetSize() > MaxAliasBytes)
            return Failure(Status::InvalidArgument);
        const std::string alias(reinterpret_cast<const char *>(input.GetPointer()), input.GetSize());
        if (!kumo::cloud::ValidAlias(alias))
            return Failure(Status::InvalidArgument);
        const auto resource = runtime_.config.find(alias);
        if (resource == runtime_.config.end())
            return Failure(Status::NotFound);

        const auto &allowed = resource->second.allowed_program_ids;
        if (!allowed.empty()) {
            u64 program_id = 0;
            if (R_FAILED(pminfoGetProgramId(&program_id, pid)) ||
                std::ranges::find(allowed, program_id) == allowed.end())
                return Failure(Status::AccessDenied);
        }

        auto *operation = new (std::nothrow) Operation(runtime_.workers);
        if (!operation)
            return Failure(Status::Busy);
        auto object = ObjectRef::Adopt(operation);
        if (const auto result = operation->CreateEvent(); R_FAILED(result))
            return result;
        if (!runtime_.workers.Submit(*operation, pid, resource->second))
            return Failure(Status::Busy);
        args.ReturnCopy({operation->ReadEvent()});
        args.ReturnObject(std::move(object));
        return 0;
    }

    Runtime &runtime_;
};

void Log(std::string_view message) { svcOutputDebugString(message.data(), message.size()); }

bool LoadConfig(Config &config, std::string &invalid_alias, kumo::cloud::ConfigSettings &settings) {
    if (R_FAILED(fsInitialize()))
        return false;
    FsFileSystem system{};
    if (R_FAILED(fsOpenBisFileSystem(&system, FsBisPartitionId_System, ""))) {
        fsExit();
        return false;
    }
    if (fsdevMountDevice("system", system) < 0) {
        fsFsClose(&system);
        fsExit();
        return false;
    }
    std::string text;
    const bool loaded = kumo::cloud::ReadFile("system:/secrets/config.json", MaxConfigBytes, text) &&
                        ParseConfig(text, config, invalid_alias, &settings) && LoadCredentials(config, invalid_alias);
    fsdevUnmountDevice("system");
    fsExit();
    return loaded;
}
} // namespace

int main() {
    if (R_FAILED(timeInitialize()) || !InitializeCrypto()) {
        Log("[secrets] clock or crypto initialization failed\n");
        return 1;
    }
    Runtime runtime;
    auto settings = kumo::cloud::MakeConfigSettings();
    std::string invalid_alias;
    if (!LoadConfig(runtime.config, invalid_alias, settings)) {
        if (!settings.Error().empty())
            Log("[secrets] " + settings.Error() + "\n");
        else if (invalid_alias.empty())
            Log("[secrets] configuration unavailable or invalid\n");
        else
            Log("[secrets] configuration or credential invalid for " + invalid_alias + "\n");
        return 1;
    }
    if (R_FAILED(socketInitializeDefault()) || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK ||
        R_FAILED(runtime.workers.Start())) {
        Log("[secrets] transport or worker initialization failed\n");
        return 1;
    }

    const bool restricted = std::ranges::any_of(runtime.config, [](const auto &entry) {
        return !entry.second.allowed_program_ids.empty();
    });
    if (restricted && R_FAILED(pminfoInitialize())) {
        Log("[secrets] process information initialization failed\n");
        return 1;
    }

    ObjectServer server({48, 48, 64});
    if (R_FAILED(server.Register({ServiceName, 24, &runtime, [](void *context) {
            return MakeObject<Root>(*static_cast<Runtime *>(context));
        }}))) {
        Log("[secrets] service registration failed\n");
        return 1;
    }
    Log("[secrets] serving sec:get\n");
    return R_FAILED(server.RunConcurrent({4})) ? 1 : 0;
}
