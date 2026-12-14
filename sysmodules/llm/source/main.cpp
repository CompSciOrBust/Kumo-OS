#include "provider.hpp"

#include <curl/curl.h>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>

#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <llm/protocol.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <mutex>

extern "C" {
u32 __nx_applet_type = AppletType_None;

int mbedtls_platform_get_entropy(psa_driver_get_entropy_flags_t flags, size_t *bits,
                                 unsigned char *output, size_t size) {
    *bits = 0;
    if (flags != PSA_DRIVER_GET_ENTROPY_FLAGS_NONE)
        return PSA_ERROR_NOT_SUPPORTED;
    if (size && R_FAILED(csrngGetRandomBytes(output, size)))
        return PSA_ERROR_INSUFFICIENT_ENTROPY;
    *bits = size * 8;
    return PSA_SUCCESS;
}

void __libnx_initheap() {
    alignas(0x1000) static char heap[24 * 1024 * 1024];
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

using namespace kumo::ipc;
using namespace kumo::llm;
using namespace kumo::llm::wire;

constexpr unsigned MaxOperations = 8;
constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

class Operation;

class Worker {
public:
    ~Worker();
    Result Start();
    bool Submit(Operation &operation);

private:
    void Run();

    kumo::Mutex mutex_;
    CondVar ready_{};
    Thread thread_{};
    bool started_ = false;
    bool stopping_ = false;
    Operation *operation_ = nullptr;
};

struct Runtime {
    Targets targets;
    std::atomic<unsigned> active{};
    std::atomic<unsigned> next_worker{};
    std::array<Worker, 2> workers;
};

class Operation final : public ServiceObject {
public:
    Operation(Runtime &runtime, Target &target) : runtime_(runtime), target_(target) {}

    ~Operation() override {
        if (eventActive(&event_))
            eventClose(&event_);
        runtime_.active.fetch_sub(1);
    }

    Result CreateEvent() { return eventCreate(&event_, false); }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Operation, NoData, NoData, 1, 0,
                [](Operation &self, const NoData &, NoData &, Arguments<1, 0> &args) {
                    return self.BeginRequest(args.In(0), false);
                }>(Begin, Mapped),
            MakeCommand<Operation, NoData, NoData, 1, 0,
                [](Operation &self, const NoData &, NoData &, Arguments<1, 0> &args) {
                    return self.BeginRequest(args.In(0), true);
                }>(BeginNative, Mapped),
            MakeCommand<Operation, NoData, NoData, 0, 0,
                [](Operation &self, const NoData &, NoData &, Arguments<0, 0> &args) -> Result {
                    args.ReturnCopy({self.event_.revent});
                    return 0;
                }>(GetEvent),
            MakeCommand<Operation, NoData, LlmReadResult, 0, 1,
                [](Operation &self, const NoData &, LlmReadResult &out, Arguments<0, 1> &args) -> Result {
                    out = self.ReadEvent(args.Out(0));
                    return 0;
                }>(Read, Mapped),
            MakeCommand<Operation, NoData, NoData, 0, 0,
                [](Operation &self, const NoData &, NoData &, Arguments<0, 0> &) -> Result {
                    self.CancelRequest();
                    return 0;
                }>(Cancel),
            MakeCommand<Operation, NoData, LlmModelInfo, 0, 1,
                [](Operation &self, const NoData &, LlmModelInfo &out, Arguments<0, 1> &args) -> Result {
                    const auto buffer = args.Out(0);
                    if (!buffer.GetPointer() || buffer.GetSize() < LlmMaxModelBytes + 1)
                        return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
                    std::memset(buffer.GetPointer(), 0, LlmMaxModelBytes + 1);
                    std::memcpy(buffer.GetPointer(), self.target_.model.data(), self.target_.model.size());
                    out = {self.target_.provider == kumo::cloud::Cloud::Aws ? LlmBedrock : LlmVertex,
                           self.target_.max_output_tokens};
                    return 0;
                }>(GetModelInfo, Mapped),
            MakeCommand<Operation, NoData, LlmUsage, 0, 0,
                [](Operation &self, const NoData &, LlmUsage &out, Arguments<0, 0> &) -> Result {
                    std::scoped_lock lock(self.mutex_);
                    if (self.outcome_.status == LlmPending)
                        return LLM_RESULT_FROM_STATUS(LlmPending);
                    out = self.outcome_.usage;
                    return 0;
                }>(GetUsage),
        });
        return commands.Dispatch(this, request, reply);
    }

    void Run() {
        const auto result = Generate(target_, body_,
            [this](std::string_view type, std::string_view json, std::string_view text) {
                return PushEvent(type, json, text);
            }, cancelled_);
        std::scoped_lock lock(mutex_);
        body_.clear();
        if (!cancelled_)
            outcome_ = stalled_ ? Outcome{LlmOutcomeUnknown, result.http_status} : result;
        eventFire(&event_);
    }

private:
    Result BeginRequest(InBuffer input, bool native) {
        if (!input.GetPointer() || !input.GetSize() || input.GetSize() > LlmMaxRequestBytes)
            return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
        std::scoped_lock lock(mutex_);
        if (submitted_ || cancelled_)
            return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
        if (!PrepareRequest(target_, {reinterpret_cast<const char *>(input.GetPointer()), input.GetSize()}, body_, native))
            return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);

        const auto start = runtime_.next_worker.fetch_add(1);
        for (size_t i = 0; i < runtime_.workers.size(); ++i) {
            if (runtime_.workers[(start + i) % runtime_.workers.size()].Submit(*this)) {
                submitted_ = true;
                return 0;
            }
        }
        body_.clear();
        return LLM_RESULT_FROM_STATUS(LlmBusy);
    }

    bool PushEvent(std::string_view type, std::string_view json, std::string_view text) {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        writer.StartObject();
        writer.Key("type");
        writer.String(type.data(), type.size());
        if (!text.empty()) {
            writer.Key("text");
            writer.String(text.data(), text.size());
        }
        writer.Key("data");
        writer.RawValue(json.data(), json.size(), rapidjson::kObjectType);
        writer.EndObject();
        if (buffer.GetSize() > LlmMaxEventBytes)
            return false;
        std::string event(buffer.GetString(), buffer.GetSize());
        std::unique_lock lock(mutex_);
        while (!cancelled_ && events_.size() == 8) {
            if (R_FAILED(condvarWaitTimeout(&writable_, mutex_.native_handle(), 5'000'000'000))) {
                stalled_ = true;
                return false;
            }
        }
        if (cancelled_)
            return false;
        events_.push_back(std::move(event));
        eventFire(&event_);
        return true;
    }

    LlmReadResult ReadEvent(OutBuffer buffer) {
        std::scoped_lock lock(mutex_);
        if (events_.empty())
            return {outcome_.status, 0, outcome_.http_status, outcome_.finish};
        const auto &front = events_.front();
        const auto size = static_cast<u32>(front.size());
        if (!buffer.GetPointer() || buffer.GetSize() < size)
            return {LlmBufferTooSmall, size, 0};
        std::memcpy(buffer.GetPointer(), front.data(), size);
        events_.pop_front();
        condvarWakeOne(&writable_);
        if (events_.empty() && outcome_.status == LlmPending)
            eventClear(&event_);
        return {LlmOk, size, 0};
    }

    void CancelRequest() {
        std::scoped_lock lock(mutex_);
        cancelled_ = true;
        if (outcome_.status == LlmPending)
            outcome_ = {LlmCancelled};
        events_.clear();
        condvarWakeOne(&writable_);
        eventFire(&event_);
    }

    Runtime &runtime_;
    Target &target_;
    kumo::Mutex mutex_;
    CondVar writable_{};
    Event event_{};
    std::atomic_bool cancelled_{};
    bool submitted_ = false;
    bool stalled_ = false;
    std::string body_;
    std::deque<std::string> events_;
    Outcome outcome_{LlmPending};
};

Worker::~Worker() {
    if (!started_)
        return;
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeOne(&ready_);
    }
    threadWaitForExit(&thread_);
    threadClose(&thread_);
}

Result Worker::Start() {
    const auto created = threadCreate(&thread_, [](void *context) {
        static_cast<Worker *>(context)->Run();
    }, this, nullptr, 128 * 1024, 44, -2);
    if (R_FAILED(created))
        return created;
    const auto result = threadStart(&thread_);
    if (R_FAILED(result))
        threadClose(&thread_);
    started_ = R_SUCCEEDED(result);
    return result;
}

bool Worker::Submit(Operation &operation) {
    std::scoped_lock lock(mutex_);
    if (stopping_ || operation_)
        return false;
    operation.Retain();
    operation_ = &operation;
    condvarWakeOne(&ready_);
    return true;
}

void Worker::Run() {
    for (;;) {
        Operation *operation;
        {
            std::unique_lock lock(mutex_);
            while (!stopping_ && !operation_)
                condvarWait(&ready_, mutex_.native_handle());
            if (!operation_)
                return;
            operation = operation_;
        }
        operation->Run();
        {
            std::scoped_lock lock(mutex_);
            operation_ = nullptr;
        }
        operation->Release();
    }
}

class Root final : public ServiceObject {
public:
    explicit Root(Runtime &runtime) : runtime_(runtime) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, NoData, 1, 0,
                [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) {
                    return self.Open(args);
                }>(OpenOperation, Mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

private:
    Result Open(Arguments<1, 0> &args) {
        const auto input = args.In(0);
        if (!input.GetPointer() || !input.GetSize() || input.GetSize() > LlmMaxAliasBytes)
            return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
        const std::string_view alias(reinterpret_cast<const char *>(input.GetPointer()), input.GetSize());
        if (!kumo::cloud::ValidAlias(alias))
            return LLM_RESULT_FROM_STATUS(LlmInvalidArgument);
        const auto found = runtime_.targets.find(alias);
        if (found == runtime_.targets.end())
            return LLM_RESULT_FROM_STATUS(LlmNotFound);
        if (runtime_.active.fetch_add(1) >= MaxOperations) {
            runtime_.active.fetch_sub(1);
            return LLM_RESULT_FROM_STATUS(LlmBusy);
        }
        auto *operation = new (std::nothrow) Operation(runtime_, *found->second);
        if (!operation) {
            runtime_.active.fetch_sub(1);
            return LLM_RESULT_FROM_STATUS(LlmBusy);
        }
        auto object = ObjectRef::Adopt(operation);
        const auto result = operation->CreateEvent();
        if (R_SUCCEEDED(result))
            args.ReturnObject(std::move(object));
        return result;
    }

    Runtime &runtime_;
};

int Fail(std::string_view message) {
    svcOutputDebugString(message.data(), message.size());
    return 1;
}

} // namespace

int main() {
    FsFileSystem system{};
    if (R_FAILED(fsInitialize()) ||
        R_FAILED(fsOpenBisFileSystem(&system, FsBisPartitionId_System, "")) ||
        fsdevMountDevice("system", system) < 0)
        return Fail("[llm] could not mount SYSTEM\n");

    mbedtls_threading_set_alt(
        [](Mutex *mutex) { mutexInit(mutex); return 0; },
        [](Mutex *) {},
        [](Mutex *mutex) { mutexLock(mutex); return 0; },
        [](Mutex *mutex) { mutexUnlock(mutex); return 0; },
        [](CondVar *condition) { condvarInit(condition); return 0; },
        [](CondVar *) {},
        [](CondVar *condition) { return static_cast<int>(condvarWakeOne(condition)); },
        [](CondVar *condition) { return static_cast<int>(condvarWakeAll(condition)); },
        [](CondVar *condition, Mutex *mutex) { return static_cast<int>(condvarWait(condition, mutex)); });
    if (R_FAILED(timeInitialize()))
        return Fail("[llm] could not initialize time\n");
    if (R_FAILED(csrngInitialize()) || psa_crypto_init() != PSA_SUCCESS)
        return Fail("[llm] could not initialize crypto\n");

    Runtime runtime;
    if (!LoadTargets(runtime.targets))
        return Fail("[llm] invalid or unavailable configuration or credentials\n");

    if (R_FAILED(socketInitializeDefault()) || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return Fail("[llm] could not initialize transport\n");
    for (auto &worker : runtime.workers) {
        if (R_FAILED(worker.Start()))
            return Fail("[llm] could not start worker\n");
    }

    ObjectServer server({24, 24, 32});
    const ObjectServer::Service service{ServiceName, 8, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context));
    }};
    if (R_FAILED(server.Register(service)))
        return Fail("[llm] could not register service\n");
    return R_FAILED(server.RunConcurrent({2})) ? 1 : 0;
}
