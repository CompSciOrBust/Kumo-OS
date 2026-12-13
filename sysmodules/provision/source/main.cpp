#include "provider.hpp"
#include "journal_file.hpp"
#include "vm_jobs.hpp"

#include <curl/curl.h>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <provision/protocol.hpp>
#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_driver_random.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sys/stat.h>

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
using namespace kumo::ipc;
using namespace kumo::provision;
using namespace kumo::provision::wire;

constexpr char Directory[] = "system:/provision-v1";
constexpr char Stage[] = "system:/provision-v1/stage";
constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};

struct BucketRecord {
    using Spec = ProvisionBucketSpec;
    using Operation = BucketCreate;
    using Reply = ProvisionBucketResult;
    using Ref = ProvisionBucketRef;
    static constexpr std::string_view Prefix = "";
    static auto &Reference(Reply &reply) { return reply.bucket; }
};

struct SqsQueueRecord {
    using Spec = ProvisionSqsQueueSpec;
    using Operation = SqsQueueCreate;
    using Reply = ProvisionSqsQueueResult;
    using Ref = ProvisionSqsQueueRef;
    static constexpr std::string_view Prefix = "sqs-";
    static auto &Reference(Reply &reply) { return reply.queue; }
};

struct PubSubTopicRecord {
    using Spec = ProvisionPubSubTopicSpec;
    using Operation = PubSubCreate;
    using Reply = ProvisionPubSubResult;
    using Ref = ProvisionPubSubRef;
    static constexpr std::string_view Prefix = "topic-";
    static auto &Reference(Reply &reply) { return reply.resource; }
};

struct PubSubPullSubscriptionRecord : PubSubTopicRecord {
    using Spec = ProvisionPubSubPullSubscriptionSpec;
    static constexpr std::string_view Prefix = "sub-";
};

struct DestroyRecord {
    using Spec = ProvisionDestroySpec;
    using Operation = Destroy;
    using Reply = ProvisionDestroyResult;
    using Ref = ProvisionDestroySpec;
    static constexpr std::string_view Prefix = "destroy-";
    static auto &Reference(Reply &reply) { return reply.target; }
};

bool ValidId(const ProvisionRequestId &id) {
    return std::ranges::any_of(id.bytes, [](u8 byte) { return byte != 0; });
}

template <typename Record>
struct Intent {
    typename Record::Spec spec;
    typename Record::Ref candidate;
};

template <typename Record>
std::string Path(const ProvisionRequestId &id) {
    return std::string(Directory) + '/' + std::string(Record::Prefix) + RequestIdHex(id);
}

class JournalMutex : public kumo::Mutex {
public:
    bool try_lock() { return ::mutexTryLock(native_handle()); }
};

class Journal {
public:
    explicit Journal(const Config &config) : vm(config), config_(config) {}

    VmJobs vm;

    template <typename Record>
    Result Run(const ProvisionRequestId &id, const typename Record::Spec &spec, typename Record::Reply &out) {
        if (!ValidId(id) || !ValidSpec(spec))
            return PROVISION_RESULT(ProvisionInvalidArgument);
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock)
            return PROVISION_RESULT(ProvisionBusy);
        const auto path = Path<Record>(id);
        Intent<Record> intent{};
        const auto existing = Read(path + ".intent", intent);
        if (existing == ReadStatus::Error)
            return PROVISION_RESULT(ProvisionStorageError);
        if (existing == ReadStatus::Present) {
            if (std::memcmp(&intent.spec, &spec, sizeof(spec)) != 0)
                return PROVISION_RESULT(ProvisionRequestMismatch);
            return ReadOutcome(path, intent, out);
        }
        // An interrupted acknowledgement can leave an orphaned result.
        typename Record::Reply old{};
        if (Read(path + ".result", old) != ReadStatus::Missing)
            return PROVISION_RESULT(ProvisionStorageError);

        typename Record::Operation operation;
        if (!Prepare(spec, operation, config_, id))
            return PROVISION_RESULT(ProvisionUnavailable);
        intent = {spec, operation.reference};
        if (!Save(path + ".intent", intent, Stage))
            return PROVISION_RESULT(ProvisionStorageError);
        out = Execute(operation);
        if (out.status == ProvisionOutcomeUnknown)
            Record::Reference(out) = intent.candidate;
        if (!Save(path + ".result", out, Stage))
            return PROVISION_RESULT(ProvisionStorageError);
        return 0;
    }

    template <typename Record>
    Result Get(const ProvisionRequestId &id, typename Record::Reply &out) {
        if (!ValidId(id))
            return PROVISION_RESULT(ProvisionInvalidArgument);
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock)
            return PROVISION_RESULT(ProvisionBusy);
        const auto path = Path<Record>(id);
        Intent<Record> intent{};
        switch (Read(path + ".intent", intent)) {
        case ReadStatus::Present: return ReadOutcome(path, intent, out);
        case ReadStatus::Missing: return PROVISION_RESULT(ProvisionNotFound);
        case ReadStatus::Error: return PROVISION_RESULT(ProvisionStorageError);
        }
        return PROVISION_RESULT(ProvisionStorageError);
    }

    template <typename Record>
    Result Acknowledge(const ProvisionRequestId &id) {
        if (!ValidId(id))
            return PROVISION_RESULT(ProvisionInvalidArgument);
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock)
            return PROVISION_RESULT(ProvisionBusy);
        const auto path = Path<Record>(id);
        // Keep the result until the intent removal has been committed.
        if (!Remove(path + ".intent") || R_FAILED(fsdevCommitDevice("system")) || !Remove(path + ".result"))
            return PROVISION_RESULT(ProvisionStorageError);
        return R_SUCCEEDED(fsdevCommitDevice("system")) ? 0 : PROVISION_RESULT(ProvisionStorageError);
    }

private:
    static bool Remove(const std::string &path) {
        return std::remove(path.c_str()) == 0 || errno == ENOENT;
    }

    template <typename Record>
    static Result ReadOutcome(const std::string &path, const Intent<Record> &intent, typename Record::Reply &out) {
        const auto status = Read(path + ".result", out);
        if (status == ReadStatus::Error ||
            (status == ReadStatus::Present &&
             (out.status < ProvisionCreated || out.status > ProvisionDestroyed)))
            return PROVISION_RESULT(ProvisionStorageError);
        if (status == ReadStatus::Missing) {
            out = {.status = ProvisionOutcomeUnknown};
            Record::Reference(out) = intent.candidate;
        }
        return 0;
    }

    const Config &config_;
    JournalMutex mutex_;
};

template <typename In, typename Out, auto Handle>
Result WithResult(Journal &journal, Arguments<1, 1> &args) {
    const auto input = args.In(0);
    const auto output = args.Out(0);
    if (!input.GetPointer() || input.GetSize() != sizeof(In) ||
        !output.GetPointer() || output.GetSize() != sizeof(Out))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    In request{};
    std::memcpy(&request, reinterpret_cast<const void *>(input.GetPointer()), sizeof(request));
    Out result{};
    const auto rc = Handle(journal, request, result);
    if (R_SUCCEEDED(rc))
        std::memcpy(reinterpret_cast<void *>(output.GetPointer()), &result, sizeof(result));
    return rc;
}

template <typename In, auto Handle>
Result SubmitVm(VmJobs &jobs, Arguments<1, 0> &args) {
    const auto input = args.In(0);
    if (!input.GetPointer() || input.GetSize() != sizeof(In))
        return PROVISION_RESULT(ProvisionInvalidArgument);
    In request{};
    std::memcpy(&request, reinterpret_cast<const void *>(input.GetPointer()), sizeof(request));
    return (jobs.*Handle)(request.id, request.spec);
}

class Root final : public ServiceObject {
public:
    explicit Root(Journal &journal) : journal_(journal) {}

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override;

private:
    template <typename Record>
    static consteval TypedCommand RunCommand(Command command) {
        using Request = CreateResourceRequest<typename Record::Spec>;
        using Reply = typename Record::Reply;
        return MakeCommand<Root, NoData, NoData, 1, 1,
            [](Root &self, const NoData &, NoData &, Arguments<1, 1> &args) -> Result {
                return WithResult<Request, Reply, [](Journal &journal, const Request &in, Reply &out) {
                    return journal.Run<Record>(in.id, in.spec, out);
                }>(self.journal_, args);
            }>(command, Mapped);
    }

    template <typename Record>
    static consteval TypedCommand GetCommand(Command command) {
        using Reply = typename Record::Reply;
        return MakeCommand<Root, NoData, NoData, 1, 1,
            [](Root &self, const NoData &, NoData &, Arguments<1, 1> &args) -> Result {
                return WithResult<ProvisionRequestId, Reply,
                    [](Journal &journal, const ProvisionRequestId &id, Reply &out) {
                        return journal.Get<Record>(id, out);
                    }>(self.journal_, args);
            }>(command, Mapped);
    }

    template <typename Record>
    static consteval TypedCommand AcknowledgeCommand(Command command) {
        return MakeCommand<Root, AcknowledgeRequest, NoData, 0, 0,
            [](Root &self, const AcknowledgeRequest &ack, NoData &, Arguments<0, 0> &) -> Result {
                return self.journal_.Acknowledge<Record>(ack.id);
            }>(command);
    }

    Journal &journal_;
};

bool Root::Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) {
    static constexpr CommandTable commands({
        RunCommand<BucketRecord>(CreateBucket),
        GetCommand<BucketRecord>(GetBucketResult),
        AcknowledgeCommand<BucketRecord>(AcknowledgeBucketResult),
        RunCommand<SqsQueueRecord>(CreateSqsQueue),
        GetCommand<SqsQueueRecord>(GetSqsQueueResult),
        AcknowledgeCommand<SqsQueueRecord>(AcknowledgeSqsQueueResult),
        RunCommand<PubSubTopicRecord>(CreatePubSubTopic),
        GetCommand<PubSubTopicRecord>(GetPubSubTopicResult),
        AcknowledgeCommand<PubSubTopicRecord>(AcknowledgePubSubTopicResult),
        RunCommand<PubSubPullSubscriptionRecord>(CreatePubSubPullSubscription),
        GetCommand<PubSubPullSubscriptionRecord>(GetPubSubPullSubscriptionResult),
        AcknowledgeCommand<PubSubPullSubscriptionRecord>(AcknowledgePubSubPullSubscriptionResult),
        RunCommand<DestroyRecord>(DestroyResource),
        GetCommand<DestroyRecord>(GetDestroyResult),
        AcknowledgeCommand<DestroyRecord>(AcknowledgeDestroyResult),
        MakeCommand<Root, NoData, NoData, 1, 0,
            [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                return SubmitVm<VmLaunchRequest, &VmJobs::Launch>(self.journal_.vm, args);
            }>(CreateVm, Mapped),
        MakeCommand<Root, NoData, NoData, 1, 0,
            [](Root &self, const NoData &, NoData &, Arguments<1, 0> &args) -> Result {
                return SubmitVm<VmTerminateRequest, &VmJobs::Terminate>(self.journal_.vm, args);
            }>(TerminateVm, Mapped),
        MakeCommand<Root, NoData, NoData, 1, 1,
            [](Root &self, const NoData &, NoData &, Arguments<1, 1> &args) -> Result {
                return WithResult<ProvisionRequestId, ProvisionVmResult,
                    [](Journal &journal, const ProvisionRequestId &id, ProvisionVmResult &out) {
                        return journal.vm.Get(id, out);
                    }>(self.journal_, args);
            }>(GetVmResult, Mapped),
        MakeCommand<Root, AcknowledgeRequest, NoData, 0, 0,
            [](Root &self, const AcknowledgeRequest &ack, NoData &, Arguments<0, 0> &) -> Result {
                return self.journal_.vm.Acknowledge(ack.id);
            }>(AcknowledgeVmResult),
    });
    return commands.Dispatch(this, request, reply);
}

int Fail(std::string_view message) {
    svcOutputDebugString(message.data(), message.size());
    return 1;
}
}

int main() {
    FsFileSystem system{};
    if (R_FAILED(fsInitialize()) ||
        R_FAILED(fsOpenBisFileSystem(&system, FsBisPartitionId_System, "")) ||
        fsdevMountDevice("system", system) < 0 ||
        (mkdir(Directory, 0700) && errno != EEXIST) ||
        R_FAILED(fsdevCommitDevice("system")))
        return Fail("[provision] could not initialize journal\n");
    if (R_FAILED(timeInitialize()) || R_FAILED(socketInitializeDefault()) ||
        curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return Fail("[provision] could not initialize cloud transport\n");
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
    if (R_FAILED(csrngInitialize()) || psa_crypto_init() != PSA_SUCCESS)
        return Fail("[provision] could not initialize crypto\n");
    Config config;
    if (!LoadConfig(config))
        return Fail("[provision] invalid or unavailable credential configuration\n");
    Journal journal(config);
    if (!journal.vm.Start())
        return Fail("[provision] could not start VM recovery worker\n");
    ObjectServer server({16, 16, 16});
    if (R_FAILED(server.Register({ServiceName, 8, &journal, [](void *context) {
            return MakeObject<Root>(*static_cast<Journal *>(context));
        }})))
        return Fail("[provision] could not register service\n");
    constexpr std::string_view ready = "[provision] prov service ready\n";
    svcOutputDebugString(ready.data(), ready.size());
    return R_FAILED(server.RunConcurrent({2})) ? 1 : 0;
}
