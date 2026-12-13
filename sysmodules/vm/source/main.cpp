#include "provider.hpp"
#include "registry.hpp"

#include <curl/curl.h>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>

#include <array>
#include <atomic>
#include <cstring>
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
    alignas(0x1000) static char heap[40 * 1024 * 1024];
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
using namespace kumo::vm;
using namespace kumo::vm::wire;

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
    std::array<Operation *, 4> queue_{};
    size_t head_ = 0;
    size_t count_ = 0;
};

struct Runtime {
    Registry registry;
    std::atomic<unsigned> active{};
    Worker worker;
    Worker state_worker;
    Worker usage_worker;
};

class Operation final : public ServiceObject {
public:
    Operation(Runtime &runtime, Target target) : runtime_(runtime), target_(std::move(target)) {}

    ~Operation() override {
        if (eventActive(&event_))
            eventClose(&event_);
        runtime_.active.fetch_sub(1);
    }

    Result CreateEvent() { return eventCreate(&event_, false); }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Operation, Request, u32, 0, 0,
                        [](Operation &self, const Request &in, u32 &out, Arguments<0, 0> &) -> Result {
                            out = self.BeginOperation(in);
                            return 0;
                        }>(Begin),
            MakeCommand<Operation, NoData, NoData, 0, 0,
                        [](Operation &self, const NoData &, NoData &, Arguments<0, 0> &args) -> Result {
                            args.ReturnCopy({self.event_.revent});
                            return 0;
                        }>(GetEvent),
            MakeCommand<Operation, NoData, VmOperationResult, 0, 1,
                        [](Operation &self, const NoData &, VmOperationResult &out, Arguments<0, 1> &args) -> Result {
                            self.ReadResult(args.Out(0), out);
                            return 0;
                        }>(GetResult, Mapped),
            MakeCommand<Operation, NoData, VmStateResult, 0, 0,
                        [](Operation &self, const NoData &, VmStateResult &out, Arguments<0, 0> &) -> Result {
                            std::scoped_lock lock(self.mutex_);
                            if (self.submitted_ && self.request_.action != VmGetState)
                                return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                            out = {self.reply_.result.status, self.reply_.state, self.reply_.result.http_status};
                            return 0;
                        }>(GetStateResult),
            MakeCommand<Operation, NoData, u32, 0, 1,
                        [](Operation &self, const NoData &, u32 &out, Arguments<0, 1> &args) -> Result {
                            const auto buffer = args.Out(0);
                            if (!buffer.GetPointer() || buffer.GetSize() != sizeof(VmInfo))
                                return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                            std::scoped_lock lock(self.mutex_);
                            if (self.submitted_ && self.request_.action != VmGetInfo)
                                return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                            out = self.reply_.result.status;
                            if (out == VmOk)
                                std::memcpy(buffer.GetPointer(), &self.reply_.info, sizeof(VmInfo));
                            return 0;
                        }>(GetInfoResult, Mapped),
            MakeCommand<Operation, UsageRequest, u32, 0, 0,
                        [](Operation &self, const UsageRequest &in, u32 &out, Arguments<0, 0> &) -> Result {
                            out = self.BeginUsageOperation(in);
                            return 0;
                        }>(BeginUsage),
            MakeCommand<Operation, NoData, u32, 0, 1,
                        [](Operation &self, const NoData &, u32 &out, Arguments<0, 1> &args) -> Result {
                            const auto buffer = args.Out(0);
                            if (!buffer.GetPointer() || buffer.GetSize() != sizeof(VmUsageHistory))
                                return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                            std::scoped_lock lock(self.mutex_);
                            if (self.submitted_ && !IsUsageAction(self.request_.action))
                                return VM_RESULT_FROM_STATUS(VmInvalidArgument);
                            out = self.reply_.result.status;
                            if (out == VmOk)
                                std::memcpy(buffer.GetPointer(), self.reply_.usage.get(), sizeof(VmUsageHistory));
                            return 0;
                        }>(GetUsageResult, Mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

    void Run() {
        auto result = IsUsageAction(request_.action)
            ? ExecuteUsage(target_, usage_request_)
            : Execute(target_, request_);
        std::scoped_lock lock(mutex_);
        reply_ = std::move(result);
        eventFire(&event_);
    }

private:
    VmStatus BeginOperation(const Request &request) {
        if (request.action > VmGetInfo ||
            (request.action != VmGetSerialOutput && (request.port || request.offset)) ||
            (request.action == VmGetSerialOutput &&
             (request.port > 4 || (target_.provider == kumo::cloud::Cloud::Aws &&
                                  (request.port > 1 || request.offset)))))
            return VmInvalidArgument;
        if (!(target_.actions & (1u << request.action)))
            return VmAccessDenied;

        std::scoped_lock lock(mutex_);
        if (submitted_)
            return VmInvalidArgument;
        request_ = request;
        auto &worker = request.action == VmGetState || request.action == VmGetInfo
            ? runtime_.state_worker : runtime_.worker;
        if (!worker.Submit(*this))
            return VmBusy;
        submitted_ = true;
        return VmOk;
    }

    VmStatus BeginUsageOperation(UsageRequest request) {
        if (!IsUsageAction(request.action) || request.reserved)
            return VmInvalidArgument;
        if (!(target_.actions & (1u << request.action)))
            return VmAccessDenied;
        if (const auto status = ResolveUsageWindow(request.window); status != VmOk)
            return status;

        std::scoped_lock lock(mutex_);
        if (submitted_)
            return VmInvalidArgument;
        request_.action = request.action;
        usage_request_ = request;
        if (!runtime_.usage_worker.Submit(*this))
            return VmBusy;
        submitted_ = true;
        return VmOk;
    }

    void ReadResult(OutBuffer buffer, VmOperationResult &out) {
        std::scoped_lock lock(mutex_);
        out = reply_.result;
        if (out.status != VmOk || reply_.serial.empty())
            return;
        if (!buffer.GetPointer() || buffer.GetSize() < reply_.serial.size()) {
            out.status = VmBufferTooSmall;
            return;
        }
        std::memcpy(buffer.GetPointer(), reply_.serial.data(), reply_.serial.size());
    }

    Runtime &runtime_;
    const Target target_;
    kumo::Mutex mutex_;
    Event event_{};
    bool submitted_ = false;
    Request request_{};
    UsageRequest usage_request_{};
    Reply reply_{};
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
    if (stopping_ || count_ == queue_.size())
        return false;
    operation.Retain();
    queue_[(head_ + count_) % queue_.size()] = &operation;
    ++count_;
    condvarWakeOne(&ready_);
    return true;
}

void Worker::Run() {
    for (;;) {
        Operation *operation;
        {
            std::unique_lock lock(mutex_);
            while (!stopping_ && !count_)
                condvarWait(&ready_, mutex_.native_handle());
            if (!count_)
                return;
            operation = queue_[head_];
            head_ = (head_ + 1) % queue_.size();
            --count_;
        }
        operation->Run();
        operation->Release();
    }
}

class Root final : public ServiceObject {
public:
    explicit Root(Runtime &runtime) : runtime_(runtime) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Root, NoData, VmProtocol, 0, 0,
                        [](Root &, const NoData &, VmProtocol &out, Arguments<0, 0> &) -> Result {
                            out = {1, 2, Actions, VmMaxAliasBytes, VmMaxSerialBytes};
                            return 0;
                        }>(GetProtocol),
            MakeCommand<Root, NoData, NoData, 1, 0,
                        [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                            return self.Open(args);
                        }>(OpenOperation, Mapped),
        });
        return commands.Dispatch(this, request, reply);
    }

private:
    Result Open(Arguments<1, 0> &args) {
        const auto input = args.In(0);
        if (!input.GetPointer() || !input.GetSize() || input.GetSize() > VmMaxAliasBytes)
            return VM_RESULT_FROM_STATUS(VmInvalidArgument);
        const std::string alias(reinterpret_cast<const char *>(input.GetPointer()), input.GetSize());
        if (!kumo::cloud::ValidAlias(alias))
            return VM_RESULT_FROM_STATUS(VmInvalidArgument);
        Target target;
        if (!runtime_.registry.Find(alias, target))
            return VM_RESULT_FROM_STATUS(VmNotFound);
        if (runtime_.active.fetch_add(1) >= MaxOperations) {
            runtime_.active.fetch_sub(1);
            return VM_RESULT_FROM_STATUS(VmBusy);
        }
        auto *operation = new (std::nothrow) Operation(runtime_, std::move(target));
        if (!operation) {
            runtime_.active.fetch_sub(1);
            return VM_RESULT_FROM_STATUS(VmBusy);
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
        return Fail("[vm] could not mount SYSTEM\n");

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
        return Fail("[vm] could not initialize time\n");
    if (R_FAILED(csrngInitialize()) || psa_crypto_init() != PSA_SUCCESS)
        return Fail("[vm] could not initialize crypto\n");

    Runtime runtime;
    if (!runtime.registry.Initialize())
        return Fail("[vm] invalid or unavailable configuration or credentials\n");

    if (R_FAILED(socketInitializeDefault()) || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK ||
        R_FAILED(runtime.worker.Start()) || R_FAILED(runtime.state_worker.Start()) ||
        R_FAILED(runtime.usage_worker.Start()))
        return Fail("[vm] could not initialize transport or worker\n");

    ObjectServer server({24, 24, 32});
    const ObjectServer::Service service{ServiceName, 8, &runtime, [](void *context) {
        return MakeObject<Root>(*static_cast<Runtime *>(context));
    }};
    const ObjectServer::Service config{ConfigService, 1, &runtime.registry, [](void *context) {
        return static_cast<Registry *>(context)->OpenConfigRoot();
    }};
    if (R_FAILED(server.Register(service)) || R_FAILED(server.Register(config)))
        return Fail("[vm] could not register service\n");
    return R_FAILED(server.RunConcurrent({2})) ? 1 : 0;
}
