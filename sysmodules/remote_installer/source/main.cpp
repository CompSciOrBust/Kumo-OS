#include "control.hpp"
#include "multipart.hpp"

#include <agw/runtime.hpp>
#include <rapidjson/document.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace {

using namespace remote_installer;
using namespace std::string_view_literals;
using HandlerContext = agw::sdk::HttpContext;
constexpr char StageDirectory[] = "sdmc:/controller-upload";
constexpr auto OperationPath = "/api/v1/controller/operations/"sv;

Mutex operation_lock;
std::atomic<unsigned> upload_sequence{};
struct Operation {
    std::string id;
    Job job;
    Outcome outcome{"queued", "queued"};
};
std::deque<Operation> operations;

struct Lock {
    Lock() { mutexLock(&operation_lock); }
    ~Lock() { mutexUnlock(&operation_lock); }
};

// Operation snapshots alternate slots so an incomplete write leaves the last
// acknowledged queue readable. Paths and arguments are recorded with lengths.
constexpr const char *QueuePaths[] = {"system:/controller-queue.0", "system:/controller-queue.1"};
constexpr u32 QueueFormat = 1;
u64 queue_generation{};

struct StoredArchive {
    char path[96]{};
    u64 size{};
    u64 program{};
    std::array<u8, 32> hash{};
    NcmContentId id{};
};

struct StoredOperation {
    char id[65]{};
    char state[32]{};
    char phase[32]{};
    Action action{};
    u64 program{};
    StoredArchive archives[2]{};
    NcmContentMetaKey key{};
    Metadata metadata{};
    u16 argument_size{};
    char arguments[1024]{};
    Result result{};
    u32 version{};
    u64 pid{};
    Result recovery{};
};

struct QueueHeader {
    u64 generation{};
    u32 format{QueueFormat};
    u32 count{};
};

void StoreArchive(StoredArchive &out, const Archive &archive) {
    std::snprintf(out.path, sizeof(out.path), "%s", archive.path.c_str());
    out.size = archive.size;
    out.program = archive.program;
    out.hash = archive.hash;
    out.id = archive.id;
}

Archive LoadArchive(const StoredArchive &archive) {
    return {archive.path, archive.size, archive.program, archive.hash, archive.id};
}

constexpr std::array States{
    "queued", "running", "succeeded", "failed", "rolled_back", "recovery_required",
    "cleanup_pending", "interrupted",
};
constexpr std::array Phases{
    "queued", "running", "recovery", "lookup", "start", "stop", "journal", "stage",
    "activate", "restart", "commit_outcome", "cleanup", "absent",
};

template <size_t N>
const char *FindLabel(const std::array<const char *, N> &labels, std::string_view text) {
    const auto label = std::find(labels.begin(), labels.end(), text);
    return label == labels.end() ? nullptr : *label;
}

std::array<u8, 32> QueueDigest(const QueueHeader &header, const std::vector<StoredOperation> &records) {
    Sha256Context context{};
    sha256ContextCreate(&context);
    sha256ContextUpdate(&context, &header, sizeof(header));
    if (!records.empty())
        sha256ContextUpdate(&context, records.data(), records.size() * sizeof(StoredOperation));
    std::array<u8, 32> digest{};
    sha256ContextGetHash(&context, digest.data());
    return digest;
}

bool SaveQueue() {
    std::vector<StoredOperation> records(operations.size());
    size_t index = 0;
    for (const auto &operation : operations) {
        auto &record = records[index++];
        const auto &job = operation.job;
        const auto &outcome = operation.outcome;
        std::snprintf(record.id, sizeof(record.id), "%s", operation.id.c_str());
        std::snprintf(record.state, sizeof(record.state), "%s", outcome.state);
        std::snprintf(record.phase, sizeof(record.phase), "%s", outcome.phase);
        record.action = job.action;
        record.program = job.program;
        StoreArchive(record.archives[0], job.program_nca);
        StoreArchive(record.archives[1], job.meta_nca);
        record.key = job.key;
        record.metadata = job.metadata;
        record.argument_size = job.arguments.size();
        std::memcpy(record.arguments, job.arguments.data(), job.arguments.size());
        record.result = outcome.result;
        record.version = outcome.version;
        record.pid = outcome.pid;
        record.recovery = outcome.recovery;
    }

    const QueueHeader header{queue_generation + 1, QueueFormat, static_cast<u32>(records.size())};
    const auto digest = QueueDigest(header, records);
    FILE *file = std::fopen(QueuePaths[header.generation % 2], "wb");
    if (!file)
        return false;
    const bool written = std::fwrite(&header, sizeof(header), 1, file) == 1 &&
        std::fwrite(records.data(), sizeof(StoredOperation), records.size(), file) == records.size() &&
        std::fwrite(digest.data(), 1, digest.size(), file) == digest.size();
    const int closed = std::fclose(file);
    if (!written || closed || R_FAILED(fsdevCommitDevice("system")))
        return false;
    queue_generation = header.generation;
    return true;
}

bool LoadQueue(Result recovery) {
    std::vector<StoredOperation> latest;
    bool found = false;
    for (const char *path : QueuePaths) {
        errno = 0;
        FILE *file = std::fopen(path, "rb");
        if (!file) {
            if (errno != ENOENT)
                return false;
            continue;
        }
        found = true;
        QueueHeader header{};
        std::array<u8, 32> digest{};
        std::vector<StoredOperation> records;
        bool valid = std::fread(&header, sizeof(header), 1, file) == 1 &&
                     header.format == QueueFormat && header.count <= 64;
        if (valid) {
            records.resize(header.count);
            valid = std::fread(records.data(), sizeof(StoredOperation), records.size(), file) == records.size() &&
                    std::fread(digest.data(), 1, digest.size(), file) == digest.size() &&
                    std::fgetc(file) == EOF && !std::ferror(file) && digest == QueueDigest(header, records);
        }
        std::fclose(file);
        if (valid && header.generation > queue_generation) {
            queue_generation = header.generation;
            latest = std::move(records);
        }
    }
    if (found && !queue_generation)
        return false;

    bool interrupted = false;
    for (const auto &record : latest) {
        if (!std::memchr(record.id, 0, sizeof(record.id)) ||
            !std::memchr(record.state, 0, sizeof(record.state)) ||
            !std::memchr(record.phase, 0, sizeof(record.phase)) ||
            !std::memchr(record.archives[0].path, 0, sizeof(record.archives[0].path)) ||
            !std::memchr(record.archives[1].path, 0, sizeof(record.archives[1].path)) ||
            record.argument_size >= sizeof(record.arguments) || record.action > Action::Stop)
            return false;
        const char *state = FindLabel(States, record.state);
        const char *phase = FindLabel(Phases, record.phase);
        if (!state || !phase)
            return false;
        Job job{record.action, record.program, LoadArchive(record.archives[0]), LoadArchive(record.archives[1]),
                record.key, record.metadata, std::string(record.arguments, record.argument_size)};
        Outcome outcome{state, phase, record.result, record.version, record.pid, record.recovery};
        if (outcome.state == "running"sv) {
            interrupted = true;
            outcome = {R_FAILED(recovery) ? "recovery_required" : "interrupted", "recovery",
                       0, 0, 0, recovery};
        }
        operations.push_back({record.id, std::move(job), outcome});
    }
    return !interrupted || SaveQueue();
}

bool Token(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

void RemoveStaging(const Job &job) {
    if (!job.program_nca.path.empty())
        std::remove(job.program_nca.path.c_str());
    if (!job.meta_nca.path.empty())
        std::remove(job.meta_nca.path.c_str());
}

bool SameJob(const Job &a, const Job &b) {
    return a.action == b.action && a.program == b.program && a.arguments == b.arguments &&
           a.program_nca.hash == b.program_nca.hash && a.meta_nca.hash == b.meta_nca.hash;
}

std::string_view RequestId(HandlerContext &context) {
    std::string_view id;
    if (!agw::sdk::SingleHeader(context.request.Headers(), "Idempotency-Key", id) ||
        id.size() > 64 || !Token(id))
        return {};
    return id;
}

void Submit(HandlerContext &context, std::string_view id, Job job) {
    int status = 202;
    bool added = false;
    {
        Lock lock;
        const auto existing = std::find_if(operations.begin(), operations.end(),
                                           [&](const Operation &op) { return op.id == id; });
        if (existing != operations.end()) {
            if (!SameJob(existing->job, job))
                status = 409;
        } else {
            const auto pending = std::count_if(operations.begin(), operations.end(), [](const Operation &op) {
                return op.outcome.state == "queued"sv || op.outcome.state == "running"sv;
            });
            if (pending >= 4) {
                status = 503;
            } else {
                std::optional<Operation> evicted;
                size_t evicted_index{};
                if (operations.size() >= 64) {
                    const auto done = std::find_if(operations.begin(), operations.end(), [](const Operation &op) {
                        return op.outcome.state != "queued"sv && op.outcome.state != "running"sv;
                    });
                    evicted_index = static_cast<size_t>(done - operations.begin());
                    evicted = std::move(*done);
                    operations.erase(done);
                }
                operations.push_back({std::string(id), std::move(job)});
                if (SaveQueue()) {
                    added = true;
                } else {
                    job = std::move(operations.back().job);
                    operations.pop_back();
                    if (evicted)
                        operations.insert(operations.begin() + evicted_index, std::move(*evicted));
                    status = 507;
                }
            }
        }
    }
    if (!added)
        RemoveStaging(job);
    if (status != 202) {
        context.Json(status, status == 409 ? R"({"error":"idempotency conflict"})" :
                         status == 507 ? R"({"error":"could not persist operation"})" :
                                         R"({"error":"operation queue full"})");
        return;
    }
    const std::string location = std::string(OperationPath) + std::string(id);
    const agw::sdk::Header headers[] = {{"Content-Type", "application/json"}, {"Location", location}};
    context.Send(202, headers, "{\"operation\":\"" + std::string(id) + "\"}");
}

AGW_POST_STREAM(1, "/api/v1/controller/installs", 2ULL * MaxArchive + 32768, Install) {
    const auto id = RequestId(context);
    std::string_view type;
    agw::sdk::SingleHeader(context.request.Headers(), "Content-Type", type);
    const auto boundary = Parameter(type, "boundary");
    if (id.empty() || Trim(type.substr(0, type.find(';'))) != "multipart/form-data" ||
        boundary.size() > 70 || !Token(boundary)) {
        context.AbandonBody();
        context.Json(400, R"({"error":"expected an Idempotency-Key and multipart NCA pair"})");
        return;
    }

    std::string base;
    struct stat existing{};
    do {
        base = std::string(StageDirectory) + "/" + std::to_string(upload_sequence++);
    } while (stat((base + "-program.nca").c_str(), &existing) == 0 ||
             stat((base + "-meta.nca").c_str(), &existing) == 0);
    Job job{.action = Action::Install};
    job.program_nca.path = base + "-program.nca";
    job.meta_nca.path = base + "-meta.nca";
    int status = 0;
    {
        Multipart multipart(boundary, job.program_nca.path, job.meta_nca.path, MaxArchive);
        std::vector<std::byte> buffer(32768);
        bool end = false;
        while (!end && !status && !context.StopRequested()) {
            size_t size{};
            const Result rc = context.ReadBody(buffer, size, end);
            if (rc == agw::sdk::WouldBlock) {
                svcSleepThread(2'000'000);
                continue;
            }
            if (R_FAILED(rc)) {
                status = 400;
                break;
            }
            status = multipart.Feed({reinterpret_cast<const char *>(buffer.data()), size}, end);
        }
        if (!end && !status)
            status = 400;
    }
    if (!status && !Inspect(job))
        status = 422;
    if (status) {
        RemoveStaging(job);
        context.AbandonBody();
        context.Json(status, R"({"error":"could not stage a valid NCA pair"})");
        return;
    }
    if (R_FAILED(fsdevCommitDevice("sdmc"))) {
        RemoveStaging(job);
        context.Json(507, R"({"error":"could not persist staged NCAs"})");
        return;
    }
    Submit(context, id, std::move(job));
}

bool ParseArguments(std::span<const std::byte> body, std::string_view program, std::string &encoded) {
    if (body.empty())
        return true;
    rapidjson::Document document;
    document.Parse(reinterpret_cast<const char *>(body.data()), body.size());
    if (document.HasParseError() || !document.IsObject() || !document.HasMember("arguments") ||
        !document["arguments"].IsArray())
        return false;
    const auto array = document["arguments"].GetArray();
    if (array.Empty())
        return true;
    encoded.assign(program);
    encoded.push_back('\0');
    for (const auto &value : array) {
        if (!value.IsString())
            return false;
        const std::string_view arg(value.GetString(), value.GetStringLength());
        if (arg.empty() || arg.find('\0') != arg.npos || arg.find('"') != arg.npos)
            return false;
        const bool quote = arg.find_first_of(" \t\r\n\v\f") != arg.npos;
        if (quote)
            encoded.push_back('"');
        encoded.append(arg);
        if (quote)
            encoded.push_back('"');
        encoded.push_back('\0');
        if (encoded.size() >= 1024)
            return false;
    }
    return true;
}

void SubmitProgram(HandlerContext &context, Action action) {
    auto program = context.Parameter("program_id");
    const auto id = RequestId(context);
    Job job{.action = action};
    if (program.starts_with("0x"))
        program.remove_prefix(2);
    if (program.empty()) {
        context.Json(400, R"({"error":"missing program ID"})");
        return;
    }
    const auto result = std::from_chars(program.data(), program.data() + program.size(), job.program, 16);
    if (id.empty() || !job.program || result.ec != std::errc{} || result.ptr != program.data() + program.size() ||
        (action == Action::Start && !ParseArguments(context.request.body, program, job.arguments))) {
        context.Json(400, R"({"error":"invalid request ID, program ID, or arguments"})");
        return;
    }
    Submit(context, id, std::move(job));
}

AGW_DELETE(2, "/api/v1/controller/programs/{program_id}", Uninstall) {
    SubmitProgram(context, Action::Uninstall);
}

AGW_POST(3, "/api/v1/controller/programs/{program_id}/start", 4096, Start) {
    SubmitProgram(context, Action::Start);
}

AGW_POST(4, "/api/v1/controller/programs/{program_id}/stop", 0, StopProgram) {
    SubmitProgram(context, Action::Stop);
}

AGW_GET(5, "/api/v1/controller/operations/{request_id}", Status) {
    Outcome outcome{};
    {
        Lock lock;
        const auto id = context.Parameter("request_id");
        const auto op = std::find_if(operations.begin(), operations.end(),
                                     [&](const Operation &entry) { return entry.id == id; });
        if (op != operations.end())
            outcome = op->outcome;
    }
    if (!*outcome.phase) {
        context.Json(404, R"({"error":"operation not found"})");
        return;
    }
    char json[256]{};
    std::snprintf(json, sizeof(json),
                  "{\"state\":\"%s\",\"phase\":\"%s\",\"result\":%u,\"recovery\":%u,\"version\":%u,\"pid\":\"%llu\"}",
                  outcome.state, outcome.phase, outcome.result, outcome.recovery, outcome.version,
                  static_cast<unsigned long long>(outcome.pid));
    context.Json(200, json);
}

constexpr auto routes = agw::sdk::MakeRouteRegistry(Install_route, Uninstall_route, Start_route,
                                                StopProgram_route, Status_route);
auto runtime = agw::sdk::MakeRuntime(routes);

void Work(void *) {
    bool reported_ready = false;
    for (;;) {
        if (!reported_ready && runtime.CurrentStartupStage() == agw::sdk::StartupStage::Finished) {
            constexpr char message[] = "[remote_installer] HTTP routes registered\n";
            svcOutputDebugString(message, sizeof(message) - 1);
            reported_ready = true;
        }
        std::string id;
        Job job;
        {
            Lock lock;
            const auto op = std::find_if(operations.begin(), operations.end(), [](const Operation &entry) {
                return entry.outcome.state == "queued"sv;
            });
            if (op != operations.end()) {
                op->outcome = {"running", "running"};
                if (SaveQueue()) {
                    id = op->id;
                    job = op->job;
                } else {
                    op->outcome = {"queued", "queued"};
                }
            }
        }
        if (id.empty()) {
            svcSleepThread(20'000'000);
            continue;
        }

        const Outcome outcome = Execute(job);
        bool saved = false;
        while (!saved) {
            {
                Lock lock;
                const auto op = std::find_if(operations.begin(), operations.end(),
                                             [&](const Operation &entry) { return entry.id == id; });
                op->outcome = outcome;
                saved = SaveQueue();
                if (!saved)
                    op->outcome = {"running", "running"};
            }
            if (!saved)
                svcSleepThread(250'000'000);
        }
        RemoveStaging(job);
    }
}

bool CheckResult(const char *step, Result result) {
    if (R_SUCCEEDED(result))
        return true;
    char message[128]{};
    const int length = std::snprintf(message, sizeof(message),
                                     "[remote_installer] %s failed (result=0x%08x)\n", step, result);
    if (length > 0 && static_cast<size_t>(length) < sizeof(message))
        svcOutputDebugString(message, length);
    return false;
}

bool CheckFileOperation(const char *step, bool succeeded) {
    if (succeeded)
        return true;
    const int error = errno;
    char message[128]{};
    const int length = std::snprintf(message, sizeof(message),
                                     "[remote_installer] %s failed (errno=%d)\n", step, error);
    if (length > 0 && static_cast<size_t>(length) < sizeof(message))
        svcOutputDebugString(message, length);
    return false;
}

bool PrepareStorage() {
    FsFileSystem system{};
    if (!CheckResult("open SYSTEM filesystem", fsOpenBisFileSystem(&system, FsBisPartitionId_System, "")))
        return false;
    if (!CheckFileOperation("mount SYSTEM filesystem", fsdevMountDevice("system", system) >= 0))
        return false;
    if (!CheckResult("mount SD filesystem", fsdevMountSdmc()))
        return false;

    // Some FS implementations return an IPC error for mkdir on an existing
    // directory. Check its type before trying to create it.
    struct stat info{};
    if (stat(StageDirectory, &info) == 0) {
        if (S_ISDIR(info.st_mode))
            return true;
        errno = ENOTDIR;
        return CheckFileOperation("open upload staging directory", false);
    }
    return CheckFileOperation("create upload staging directory", mkdir(StageDirectory, 0700) == 0);
}

bool CleanStaging() {
    DIR *directory = opendir(StageDirectory);
    if (!directory)
        return false;
    while (const auto *entry = readdir(directory)) {
        const std::string_view name(entry->d_name);
        if (!name.ends_with("-program.nca") && !name.ends_with("-meta.nca"))
            continue;
        const auto path = std::string(StageDirectory) + "/" + std::string(name);
        const bool queued = std::any_of(operations.begin(), operations.end(), [&](const Operation &operation) {
            return operation.outcome.state == "queued"sv &&
                   (operation.job.program_nca.path == path || operation.job.meta_nca.path == path);
        });
        if (!queued)
            std::remove(path.c_str());
    }
    closedir(directory);
    return true;
}

} // namespace

int main() {
    if (!CheckResult("initialize FS", fsInitialize()) || !PrepareStorage() ||
        !CheckResult("initialize NCM", ncmInitialize()) ||
        !CheckResult("initialize pm:shell", pmshellInitialize()) ||
        !CheckResult("initialize location resolver", lrInitialize()) ||
        !CheckResult("initialize loader shell", ldrShellInitialize()))
        return 1;
    const Result recovery = Recover();
    if (R_FAILED(recovery)) {
        constexpr char message[] = "[remote_installer] transaction recovery pending\n";
        svcOutputDebugString(message, sizeof(message) - 1);
    }
    errno = 0;
    if (!CheckFileOperation("load operation queue", LoadQueue(recovery)) ||
        !CheckFileOperation("clean upload staging directory", CleanStaging()))
        return 1;
    mutexInit(&operation_lock);
    Thread worker{};
    if (!CheckResult("create operation worker", threadCreate(&worker, Work, nullptr, nullptr, 128 * 1024, 46, -2)) ||
        !CheckResult("start operation worker", threadStart(&worker)))
        return 1;
    const Result result = runtime.Run();
    if (R_SUCCEEDED(result))
        return 0;
    const auto failure = runtime.LastStartupError();
    const char *step = "run gateway routes";
    switch (failure.stage) {
    case agw::sdk::StartupStage::Connect:
        step = "connect to gateway";
        break;
    case agw::sdk::StartupStage::CheckProtocol:
        step = "check gateway protocol";
        break;
    case agw::sdk::StartupStage::RegisterRoutes:
        step = "register HTTP routes";
        break;
    default:
        break;
    }
    CheckResult(step, result);
    return 1;
}
