#include "control.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>

namespace remote_installer {
namespace {

constexpr Result IoError = MAKERESULT(Module_Libnx, LibnxError_IoError);
constexpr Result Unsupported = MAKERESULT(Module_Libnx, LibnxError_BadInput);
constexpr Result ProcessAbsent = MAKERESULT(15, 1);
constexpr Result MetadataAbsent = MAKERESULT(5, 7);
constexpr Result ContentAbsent = MAKERESULT(5, 5);
constexpr const char *JournalPaths[] = {
    "system:/controller-transaction.0", "system:/controller-transaction.1",
};
u64 journal_generation{};
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;

template <typename T>
T Field(const u8 *bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

bool InspectArchive(Archive &archive, u8 type) {
    File file(std::fopen(archive.path.c_str(), "rb"), &std::fclose);
    std::array<u8, 16384> block{};
    if (!file || std::fread(block.data(), 1, 0xc00, file.get()) != 0xc00 ||
        std::memcmp(block.data() + 0x200, "NCA3", 4) != 0 || block[0x205] != type)
        return false;

    archive.size = Field<u64>(block.data(), 0x208);
    archive.program = Field<u64>(block.data(), 0x210);
    if (!archive.program || archive.size < 0xc00 || archive.size > MaxArchive)
        return false;

    Sha256Context hash{};
    sha256ContextCreate(&hash);
    sha256ContextUpdate(&hash, block.data(), 0xc00);
    for (u64 offset = 0xc00; offset < archive.size;) {
        const size_t count = std::min<u64>(block.size(), archive.size - offset);
        if (std::fread(block.data(), 1, count, file.get()) != count)
            return false;
        sha256ContextUpdate(&hash, block.data(), count);
        offset += count;
    }
    if (std::fgetc(file.get()) != EOF || std::ferror(file.get()))
        return false;
    sha256ContextGetHash(&hash, archive.hash.data());
    std::memcpy(&archive.id, archive.hash.data(), sizeof(archive.id));
    return true;
}

bool ReadCnmt(const Archive &archive, std::array<u8, 0x78> &bytes) {
    // Kumo exposes the verified Meta NCA section through its FS service.
    char path[FS_MAX_PATH]{};
    std::snprintf(path, sizeof(path), "@Sdcard:%s", archive.path.c_str() + 5);
    FsFileSystem filesystem{};
    if (R_FAILED(fsOpenFileSystem(&filesystem, FsFileSystemType_ContentMeta, path)))
        return false;

    char root[FS_MAX_PATH] = "/";
    FsDir directory{};
    bool valid = false;
    if (R_SUCCEEDED(fsFsOpenDirectory(&filesystem, root, FsDirOpenMode_ReadFiles, &directory))) {
        FsDirectoryEntry entry{};
        s64 count{};
        if (R_SUCCEEDED(fsDirRead(&directory, &count, 1, &entry)) && count == 1 &&
            std::memchr(entry.name, 0, sizeof(entry.name)) &&
            std::string_view(entry.name).ends_with(".cnmt")) {
            const int length = std::snprintf(path, sizeof(path), "/%s", entry.name);
            FsFile file{};
            if (length > 0 && static_cast<size_t>(length) < sizeof(path) &&
                R_SUCCEEDED(fsFsOpenFile(&filesystem, path, FsOpenMode_Read, &file))) {
                u64 read{};
                s64 size{};
                valid = R_SUCCEEDED(fsFileGetSize(&file, &size)) &&
                        size == static_cast<s64>(bytes.size()) &&
                        R_SUCCEEDED(fsFileRead(&file, 0, bytes.data(), bytes.size(), FsReadOption_None, &read)) &&
                        read == bytes.size();
                fsFileClose(&file);
            }
            valid = valid && R_SUCCEEDED(fsDirRead(&directory, &count, 1, &entry)) && count == 0;
        }
        fsDirClose(&directory);
    }
    fsFsClose(&filesystem);
    return valid;
}

struct Store {
    NcmContentStorage content{};
    NcmContentMetaDatabase database{};

    ~Store() {
        ncmContentMetaDatabaseClose(&database);
        ncmContentStorageClose(&content);
    }

    Result Open() {
        Result rc = ncmOpenContentStorage(&content, NcmStorageId_BuiltInSystem);
        if (R_SUCCEEDED(rc))
            rc = ncmOpenContentMetaDatabase(&database, NcmStorageId_BuiltInSystem);
        return rc;
    }
};

struct Snapshot {
    NcmContentMetaKey key{};
    Metadata metadata{};
};

struct Transaction {
    u32 format = 1;
    bool had_old{};
    bool has_new{};
    bool was_running{};
    bool stopped{};
    bool activating{};
    bool committed{};
    u16 argument_size{};
    Snapshot old{};
    Snapshot next{};
    bool owns[2]{};
    NcmPlaceHolderId placeholders[2]{};
    char arguments[1024]{};
};

struct JournalRecord {
    u64 generation{};
    bool active{};
    Transaction transaction{};
    std::array<u8, 32> digest{};
};

void HashRecord(JournalRecord &record) {
    sha256CalculateHash(record.digest.data(), &record, offsetof(JournalRecord, digest));
}

Result WriteJournal(const Transaction *transaction) {
    JournalRecord record{};
    record.generation = journal_generation + 1;
    record.active = transaction != nullptr;
    if (transaction)
        record.transaction = *transaction;
    HashRecord(record);

    // Write the other slot so a failed or torn write leaves the last intent readable.
    FILE *file = std::fopen(JournalPaths[record.generation % 2], "wb");
    if (!file)
        return IoError;
    const bool written = std::fwrite(&record, sizeof(record), 1, file) == 1;
    const int closed = std::fclose(file);
    if (!written || closed)
        return IoError;
    const Result rc = fsdevCommitDevice("system");
    if (R_SUCCEEDED(rc))
        journal_generation = record.generation;
    return rc;
}

Result Save(const Transaction &transaction) {
    return WriteJournal(&transaction);
}

Result ClearJournal() {
    return WriteJournal(nullptr);
}

Result Find(Store &store, u64 program, Snapshot &snapshot) {
    s32 total{};
    s32 written{};
    Result rc = ncmContentMetaDatabaseList(&store.database, &total, &written, &snapshot.key, 1,
                                           NcmContentMetaType_Unknown, 0, program, program,
                                           NcmContentInstallType_Unknown);
    if (R_FAILED(rc))
        return rc;
    if (!total)
        return MetadataAbsent;
    if (total != 1 || written != 1)
        return Unsupported;
    u64 size{};
    rc = ncmContentMetaDatabaseGet(&store.database, &snapshot.key, &size,
                                   &snapshot.metadata, sizeof(snapshot.metadata));
    if (R_FAILED(rc))
        return rc;
    const auto &meta = snapshot.metadata;
    if (size != sizeof(meta) || snapshot.key.type != NcmContentMetaType_SystemProgram ||
        snapshot.key.install_type != NcmContentInstallType_Full || meta.header.extended_header_size ||
        meta.header.content_count != 2 || meta.contents[0].content_type != NcmContentType_Meta ||
        meta.contents[1].content_type != NcmContentType_Program)
        return Unsupported;
    return 0;
}

Result Query(u64 program, u64 &pid) {
    pid = 0;
    const Result rc = pmshellGetProcessId(&pid, program);
    return R_VALUE(rc) == ProcessAbsent ? 0 : rc;
}

Result Stop(u64 program) {
    u64 pid{};
    Result rc = Query(program, pid);
    if (R_FAILED(rc) || !pid)
        return rc;
    rc = pmshellTerminateProcess(pid);
    if (R_FAILED(rc) && R_VALUE(rc) != ProcessAbsent)
        return rc;
    for (int attempt = 0; attempt < 100; ++attempt) {
        rc = Query(program, pid);
        if (R_FAILED(rc) || !pid)
            return rc;
        svcSleepThread(50'000'000);
    }
    return MAKERESULT(Module_Libnx, LibnxError_Timeout);
}

Result VerifyProgramPath(Store &store, const Snapshot &snapshot) {
    char expected[FS_MAX_PATH]{};
    Result rc = ncmContentStorageGetPath(&store.content, expected, sizeof(expected),
                                         &snapshot.metadata.contents[1].content_id);
    if (R_FAILED(rc))
        return rc;

    // The resolver reads the live NCM database on each lookup. Refresh would
    // also clear redirects for unrelated programs.
    LrLocationResolver resolver{};
    rc = lrOpenLocationResolver(NcmStorageId_BuiltInSystem, &resolver);
    if (R_FAILED(rc))
        return rc;
    char resolved[FS_MAX_PATH]{};
    rc = lrLrResolveProgramPath(&resolver, snapshot.key.id, resolved);
    serviceClose(&resolver.s);
    if (R_FAILED(rc))
        return rc;
    return std::strncmp(expected, resolved, sizeof(expected)) == 0 ? 0 : Unsupported;
}

Result Launch(u64 program, u64 &pid, std::string_view arguments = {}) {
    Result rc = Query(program, pid);
    if (R_FAILED(rc) || pid)
        return rc;
    if (!arguments.empty()) {
        rc = ldrShellSetProgramArguments(program, arguments.data(), arguments.size());
        if (R_FAILED(rc))
            return rc;
    }
    const NcmProgramLocation location{.program_id = program, .storageID = NcmStorageId_BuiltInSystem};
    rc = pmshellLaunchProgram(0, &location, &pid);
    const auto clear = ldrShellSetProgramArguments(program, "", 0);
    if (R_FAILED(rc))
        return rc;
    u64 observed{};
    rc = Query(program, observed);
    if (R_FAILED(rc) || observed != pid || !pid)
        return R_FAILED(rc) ? rc : IoError;
    return clear;
}

std::string ArgumentPath(u64 program) {
    char path[64]{};
    std::snprintf(path, sizeof(path), "system:/controller-args-%016llx",
                  static_cast<unsigned long long>(program));
    return path;
}

Result SaveArguments(u64 program, std::string_view arguments) {
    const auto path = ArgumentPath(program);
    File file(std::fopen(path.c_str(), "wb"), &std::fclose);
    if (!file)
        return IoError;
    const bool written = std::fwrite(arguments.data(), 1, arguments.size(), file.get()) == arguments.size();
    const int closed = std::fclose(file.release());
    return written && !closed ? fsdevCommitDevice("system") : IoError;
}

Result LoadArguments(u64 program, Transaction &transaction) {
    const auto path = ArgumentPath(program);
    errno = 0;
    File file(std::fopen(path.c_str(), "rb"), &std::fclose);
    if (!file)
        return errno == ENOENT ? 0 : IoError;
    const size_t count = std::fread(transaction.arguments, 1, sizeof(transaction.arguments), file.get());
    if (count == sizeof(transaction.arguments) || std::ferror(file.get()))
        return IoError;
    transaction.argument_size = count;
    return 0;
}

bool Eligible(u64 program) {
    // The gateway and boot services keep the controller reachable during a mutation.
    switch (program) {
    case 0x010000000000000f: // nifm
    case 0x0100000000000012: // BSD sockets
    case 0x0100000000000021: // PSC
    case 0x0100000000000024: // SSL
    case 0x0100000000000031: // glue
    case 0x01000000000000e0: // launcher
    case 0x01000000000010fa: // gateway
    case 0x0100000000001102: // controller
        return false;
    default:
        return true;
    }
}

Result RemoveKey(Store &store, const NcmContentMetaKey &key) {
    const auto rc = ncmContentMetaDatabaseRemove(&store.database, &key);
    return R_VALUE(rc) == MetadataAbsent ? 0 : rc;
}

Result Put(Store &store, const Snapshot &snapshot) {
    return ncmContentMetaDatabaseSet(&store.database, &snapshot.key,
                                     &snapshot.metadata, sizeof(snapshot.metadata));
}

Result DeleteUnreferenced(Store &store, const NcmContentId &id) {
    bool orphan{};
    Result rc = ncmContentMetaDatabaseLookupOrphanContent(&store.database, &orphan, &id, 1);
    if (R_SUCCEEDED(rc) && orphan)
        rc = ncmContentStorageDelete(&store.content, &id);
    return R_VALUE(rc) == ContentAbsent ? 0 : rc;
}

Result Reconcile(Store &store, const Transaction &transaction) {
    if (!transaction.committed && transaction.activating) {
        const u64 program = transaction.had_old ? transaction.old.key.id : transaction.next.key.id;
        Result rc = Stop(program);
        if (R_SUCCEEDED(rc) && transaction.has_new)
            rc = RemoveKey(store, transaction.next.key);
        if (R_SUCCEEDED(rc) && transaction.had_old)
            rc = Put(store, transaction.old);
        if (R_SUCCEEDED(rc))
            rc = ncmContentMetaDatabaseCommit(&store.database);
        if (R_SUCCEEDED(rc) && transaction.had_old)
            rc = VerifyProgramPath(store, transaction.old);
        u64 pid{};
        if (R_SUCCEEDED(rc) && transaction.was_running)
            rc = Launch(program, pid, {transaction.arguments, transaction.argument_size});
        if (R_FAILED(rc))
            return rc;
    }

    if (!transaction.committed && transaction.stopped && !transaction.activating && transaction.was_running) {
        u64 pid{};
        const Result rc = Launch(transaction.old.key.id, pid, {transaction.arguments, transaction.argument_size});
        if (R_FAILED(rc))
            return rc;
    }

    for (size_t i = 0; i < 2; ++i) {
        if (transaction.owns[i]) {
            bool present{};
            Result rc = ncmContentStorageHasPlaceHolder(&store.content, &present, &transaction.placeholders[i]);
            if (R_SUCCEEDED(rc) && present)
                rc = ncmContentStorageDeletePlaceHolder(&store.content, &transaction.placeholders[i]);
            if (R_FAILED(rc))
                return rc;
        }
        const NcmContentInfo *obsolete = nullptr;
        if (transaction.committed && transaction.had_old)
            obsolete = &transaction.old.metadata.contents[i];
        if (!transaction.committed && transaction.owns[i])
            obsolete = &transaction.next.metadata.contents[i == 0 ? 1 : 0];
        if (obsolete) {
            const Result rc = DeleteUnreferenced(store, obsolete->content_id);
            if (R_FAILED(rc))
                return rc;
        }
    }
    if (transaction.committed && !transaction.has_new) {
        const auto path = ArgumentPath(transaction.old.key.id);
        if (std::remove(path.c_str()) && errno != ENOENT)
            return IoError;
    }
    return ClearJournal();
}

Result Prepare(Store &store, const Archive &archive, Transaction &transaction, size_t index) {
    bool present{};
    Result rc = ncmContentStorageHas(&store.content, &present, &archive.id);
    if (R_FAILED(rc))
        return rc;
    std::array<u8, 16384> bytes{};
    if (present) {
        s64 size{};
        rc = ncmContentStorageGetSizeFromContentId(&store.content, &size, &archive.id);
        if (R_FAILED(rc) || size != static_cast<s64>(archive.size))
            return R_FAILED(rc) ? rc : Unsupported;
        Sha256Context hash{};
        sha256ContextCreate(&hash);
        for (u64 offset = 0; offset < archive.size;) {
            const size_t count = std::min<u64>(bytes.size(), archive.size - offset);
            rc = ncmContentStorageReadContentIdFile(&store.content, bytes.data(), count, &archive.id, offset);
            if (R_FAILED(rc))
                return rc;
            sha256ContextUpdate(&hash, bytes.data(), count);
            offset += count;
        }
        std::array<u8, 32> digest{};
        sha256ContextGetHash(&hash, digest.data());
        return digest == archive.hash ? 0 : Unsupported;
    }

    auto &placeholder = transaction.placeholders[index];
    rc = ncmContentStorageGeneratePlaceHolderId(&store.content, &placeholder);
    if (R_FAILED(rc))
        return rc;
    transaction.owns[index] = true;
    rc = Save(transaction);
    if (R_FAILED(rc))
        return rc;
    rc = ncmContentStorageCreatePlaceHolder(&store.content, &archive.id, &placeholder, archive.size);
    File file(std::fopen(archive.path.c_str(), "rb"), &std::fclose);
    if (!file)
        return IoError;
    Sha256Context hash{};
    sha256ContextCreate(&hash);
    for (u64 offset = 0; R_SUCCEEDED(rc) && offset < archive.size;) {
        const size_t count = std::min<u64>(bytes.size(), archive.size - offset);
        if (std::fread(bytes.data(), 1, count, file.get()) != count)
            return IoError;
        sha256ContextUpdate(&hash, bytes.data(), count);
        rc = ncmContentStorageWritePlaceHolder(&store.content, &placeholder, offset, bytes.data(), count);
        offset += count;
    }
    std::array<u8, 32> digest{};
    sha256ContextGetHash(&hash, digest.data());
    if (R_SUCCEEDED(rc) && digest != archive.hash)
        rc = IoError;
    return rc;
}

} // namespace

bool Inspect(Job &job) {
    if (!InspectArchive(job.program_nca, 0) || !InspectArchive(job.meta_nca, 1))
        return false;
    std::array<u8, 0x78> bytes{};
    if (!ReadCnmt(job.meta_nca, bytes))
        return false;
    const auto id = Field<u64>(bytes.data(), 0);
    const auto info = Field<NcmPackagedContentInfo>(bytes.data(), 0x20);
    const u64 size = info.info.size_low | (static_cast<u64>(info.info.size_high) << 32);
    if (id != job.program_nca.program || id != job.meta_nca.program ||
        bytes[12] != NcmContentMetaType_SystemProgram || bytes[13] ||
        Field<u16>(bytes.data(), 14) || Field<u16>(bytes.data(), 16) != 1 ||
        Field<u16>(bytes.data(), 18) || bytes[22] ||
        size != job.program_nca.size || info.info.content_type != NcmContentType_Program ||
        std::memcmp(info.hash, job.program_nca.hash.data(), sizeof(info.hash)) ||
        std::memcmp(&info.info.content_id, &job.program_nca.id, sizeof(job.program_nca.id)))
        return false;
    job.program = id;
    job.key = {.id = id, .version = Field<u32>(bytes.data(), 8), .type = NcmContentMetaType_SystemProgram};
    job.metadata.header.content_count = 2;
    job.metadata.header.attributes = bytes[20];
    job.metadata.contents[0] = {
        .content_id = job.meta_nca.id,
        .size_low = static_cast<u32>(job.meta_nca.size),
        .content_type = NcmContentType_Meta,
    };
    job.metadata.contents[1] = info.info;
    return true;
}

Result Recover() {
    JournalRecord latest{};
    bool found_file = false;
    for (const char *path : JournalPaths) {
        errno = 0;
        File file(std::fopen(path, "rb"), &std::fclose);
        if (!file) {
            if (errno != ENOENT)
                return IoError;
            continue;
        }
        found_file = true;
        JournalRecord record{};
        if (std::fread(&record, sizeof(record), 1, file.get()) != 1 ||
            std::fgetc(file.get()) != EOF || std::ferror(file.get()) ||
            record.transaction.format != 1)
            continue;
        const auto digest = record.digest;
        HashRecord(record);
        if (record.digest == digest && record.generation > latest.generation)
            std::memcpy(&latest, &record, sizeof(latest));
    }
    if (!latest.generation && found_file)
        return IoError;
    journal_generation = latest.generation;
    if (!latest.active)
        return 0;

    Store store;
    const Result rc = store.Open();
    return R_FAILED(rc) ? rc : Reconcile(store, latest.transaction);
}

Outcome Execute(const Job &job) {
    Outcome outcome{};
    outcome.phase = "recovery";
    outcome.result = Recover();
    if (R_FAILED(outcome.result)) {
        outcome.state = "recovery_required";
        return outcome;
    }

    Store store;
    outcome.phase = "lookup";
    if (!Eligible(job.program)) {
        outcome.result = Unsupported;
        return outcome;
    }
    outcome.result = store.Open();
    if (R_FAILED(outcome.result))
        return outcome;
    Transaction transaction{};
    const Result found = Find(store, job.program, transaction.old);
    transaction.had_old = R_SUCCEEDED(found);
    if (!transaction.had_old && R_VALUE(found) != MetadataAbsent) {
        outcome.result = found;
        return outcome;
    }
    outcome.version = transaction.had_old ? transaction.old.key.version : 0;
    if (job.action == Action::Start || job.action == Action::Stop) {
        outcome.phase = job.action == Action::Start ? "start" : "stop";
        if (!transaction.had_old && job.action == Action::Start)
            outcome.result = found;
        else if (job.action == Action::Start) {
            outcome.result = Query(job.program, outcome.pid);
            if (R_SUCCEEDED(outcome.result) && outcome.pid && !job.arguments.empty()) {
                outcome.result = LoadArguments(job.program, transaction);
                const std::string_view previous(transaction.arguments, transaction.argument_size);
                if (R_SUCCEEDED(outcome.result) && previous != job.arguments)
                    outcome.result = Unsupported;
            } else if (R_SUCCEEDED(outcome.result) && !outcome.pid) {
                outcome.result = Launch(job.program, outcome.pid, job.arguments);
                if (R_SUCCEEDED(outcome.result))
                    outcome.result = SaveArguments(job.program, job.arguments);
            }
        } else if (transaction.had_old) {
            outcome.result = Stop(job.program);
        }
        outcome.state = R_SUCCEEDED(outcome.result) ? "succeeded" : "failed";
        return outcome;
    }

    transaction.has_new = job.action == Action::Install;
    transaction.next = {job.key, job.metadata};
    if (!transaction.has_new && !transaction.had_old)
        return {"succeeded", "absent"};
    u64 pid{};
    outcome.result = Query(job.program, pid);
    if (R_FAILED(outcome.result))
        return outcome;
    transaction.was_running = pid != 0;
    if (!transaction.had_old && pid) {
        outcome.result = Unsupported;
        return outcome;
    }
    if (transaction.had_old) {
        outcome.result = LoadArguments(job.program, transaction);
        if (R_FAILED(outcome.result))
            return outcome;
    }

    outcome.phase = "journal";
    outcome.result = Save(transaction);
    if (R_FAILED(outcome.result))
        return outcome;
    auto finish_failed = [&] {
        outcome.recovery = Reconcile(store, transaction);
        outcome.state = R_SUCCEEDED(outcome.recovery) ? "rolled_back" : "recovery_required";
        return outcome;
    };

    if (transaction.has_new) {
        outcome.phase = "stage";
        outcome.result = Prepare(store, job.program_nca, transaction, 0);
        if (R_SUCCEEDED(outcome.result))
            outcome.result = Prepare(store, job.meta_nca, transaction, 1);
        if (R_FAILED(outcome.result))
            return finish_failed();
    }

    outcome.phase = "stop";
    transaction.stopped = true; // Durable intent, including a crash during termination.
    outcome.result = Save(transaction);
    if (R_FAILED(outcome.result)) {
        outcome.state = "recovery_required";
        return outcome;
    }
    if (transaction.had_old)
        outcome.result = Stop(job.program);
    if (R_FAILED(outcome.result))
        return finish_failed();

    outcome.phase = "activate";
    transaction.activating = true;
    outcome.result = Save(transaction);
    if (R_FAILED(outcome.result)) {
        outcome.state = "recovery_required";
        return outcome;
    }
    if (transaction.owns[0])
        outcome.result = ncmContentStorageRegister(&store.content, &job.program_nca.id, &transaction.placeholders[0]);
    if (R_SUCCEEDED(outcome.result) && transaction.owns[1])
        outcome.result = ncmContentStorageRegister(&store.content, &job.meta_nca.id, &transaction.placeholders[1]);
    if (R_SUCCEEDED(outcome.result) && transaction.had_old)
        outcome.result = RemoveKey(store, transaction.old.key);
    if (R_SUCCEEDED(outcome.result) && transaction.has_new)
        outcome.result = Put(store, transaction.next);
    if (R_SUCCEEDED(outcome.result))
        outcome.result = ncmContentMetaDatabaseCommit(&store.database);
    if (R_SUCCEEDED(outcome.result) && transaction.has_new)
        outcome.result = VerifyProgramPath(store, transaction.next);
    if (R_FAILED(outcome.result))
        return finish_failed();

    if (transaction.has_new && transaction.had_old) {
        outcome.phase = "restart";
        outcome.result = Launch(job.program, outcome.pid, {transaction.arguments, transaction.argument_size});
        if (R_FAILED(outcome.result))
            return finish_failed();
    }

    outcome.phase = "commit_outcome";
    transaction.committed = true;
    outcome.result = Save(transaction);
    if (R_FAILED(outcome.result)) {
        outcome.state = "recovery_required";
        return outcome;
    }
    outcome.phase = "cleanup";
    outcome.version = transaction.has_new ? job.key.version : 0;
    outcome.recovery = Reconcile(store, transaction);
    outcome.state = R_SUCCEEDED(outcome.recovery) ? "succeeded" : "cleanup_pending";
    return outcome;
}

} // namespace remote_installer
