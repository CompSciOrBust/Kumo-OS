#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <sqlite/protocol.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <limits>
#include <string_view>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(16) static char heap[16 * 1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    const Result rc = smInitialize();
    if (R_FAILED(rc)) diagAbortWithResult(rc);
    const Result fs_rc = fsInitialize();
    if (R_FAILED(fs_rc)) diagAbortWithResult(fs_rc);
}

void __appExit() { fsExit(); smExit(); }
void __libnx_exit(int) { svcExitProcess(); }

struct HorizonFile;
static constexpr Result NotFound = MAKERESULT(2, 1);
static constexpr Result AlreadyExists = MAKERESULT(2, 2);
static constexpr Result NotEnoughFreeSpace = MAKERESULT(2, 30);
static constexpr Result PermissionDenied = MAKERESULT(2, 6400);
static constexpr Result InvalidPath = MAKERESULT(2, 6005);
using sqlite::MaxDatabasePath;
static constexpr size_t MaxSessions = 8;
// Use the largest logical sector supported by our FatFs configuration. SQLite
// uses this value for rollback-journal coverage and alignment.
static constexpr int JournalSectorSize = 4096;
struct SharedFile {
    char path[MaxDatabasePath + 1];
    FsFile file;
    HorizonFile *handles;
};
struct HorizonFile {
    sqlite3_file base;
    FsFile local_file;
    FsFile *file;
    SharedFile *shared;
    HorizonFile *next;
    int lock;
};
// The IPC server and SQLite run on one thread. Each database shares one FatFs
// handle, since FatFs disallows duplicate opens when a handle can write.
static SharedFile databases[MaxSessions]{};
// Set only while the single service thread initializes a newly created database.
static bool *initializing_journal = nullptr;
// libnx sends a fixed FS_MAX_PATH-byte descriptor for filesystem paths.
struct FsPath {
    char data[FS_MAX_PATH]{};
    explicit FsPath(const char *path) { std::strcpy(data, path); }
};
struct Volume {
    const char *name;
    FsBisPartitionId id;
    bool sd;
    FsFileSystem fs{};
    bool opened = false;
};
static Volume volumes[] = {
    {"system", FsBisPartitionId_System, false},
    {"user", FsBisPartitionId_User, false},
    {"safe", FsBisPartitionId_SafeMode, false},
    {"prodinfof", FsBisPartitionId_CalibrationFile, false},
    {"sdmc", FsBisPartitionId_System, true},
};
// Parse an absolute volume path, without normalizing aliases or accepting traversal.
static bool Resolve(const char *path, Volume **volume, const char **relative) {
    if (!path) return false;
    for (auto &v : volumes) {
        const size_t n = std::strlen(v.name);
        if (std::strncmp(path, v.name, n) || path[n] != ':' || path[n + 1] != '/') continue;
        const char *p = path + n + 2;
        if (!*p) return false;
        while (*p) {
            const char *component = p;
            while (*p && *p != '/') {
                if (static_cast<unsigned char>(*p) < 32 || std::strchr("\\:\"*?<>|", *p)) return false;
                ++p;
            }
            const size_t len = p - component;
            if (!len || p[-1] == '.' || p[-1] == ' ') return false;
            if (*p && !*++p) return false;
        }
        *volume = &v; *relative = path + n + 1; return true;
    }
    return false;
}
static Result OpenVolume(Volume *v) {
    if (!v->opened) {
        const Result rc = v->sd ? fsOpenSdCardFileSystem(&v->fs) : fsOpenBisFileSystem(&v->fs, v->id, FsPath("").data);
        if (R_FAILED(rc)) return rc;
        v->opened = true;
    }
    return 0;
}
static u32 FileMode(bool writable) {
    return FsOpenMode_Read | (writable ? FsOpenMode_Write | FsOpenMode_Append : 0);
}
static int OpenMainFile(HorizonFile *file, Volume *volume, const char *path, const char *relative) {
    SharedFile *available = nullptr;
    for (auto &entry : databases) {
        if (!entry.handles) {
            if (!available) available = &entry;
        } else if (std::strcmp(entry.path, path) == 0) {
            file->shared = &entry;
            break;
        }
    }
    if (!file->shared) {
        if (!available) return SQLITE_BUSY;
        if (R_FAILED(fsFsOpenFile(&volume->fs, FsPath(relative).data, FileMode(true), &available->file))) return SQLITE_CANTOPEN;
        std::strcpy(available->path, path);
        file->shared = available;
    }
    file->file = &file->shared->file;
    file->next = file->shared->handles;
    file->shared->handles = file;
    return SQLITE_OK;
}

static int OtherLocks(const HorizonFile *file) {
    int highest = SQLITE_LOCK_NONE;
    for (const auto *other = file->shared->handles; other; other = other->next) {
        if (other != file && other->lock > highest) highest = other->lock;
    }
    return highest;
}

#ifdef HORIZON_SQLITE_CRASH_TEST
static u32 crash_checkpoint;
static unsigned crash_database_writes;
static constexpr u32 FailJournalOpen = 5;

static void CrashCheckpoint(u32 checkpoint) {
    if (crash_checkpoint != checkpoint) return;
    char message[64];
    const int length = std::snprintf(message, sizeof(message), "[sqlite_crash] CUT %u\n", checkpoint);
    svcOutputDebugString(message, length);
    // Wait for the host to kill QEMU without guest shutdown or cleanup.
    for (;;) svcSleepThread(1000000000);
}
#endif

static int FileClose(sqlite3_file *f) {
    auto *file = reinterpret_cast<HorizonFile *>(f);
    if (file->shared) {
        auto **link = &file->shared->handles;
        while (*link != file) link = &(*link)->next;
        *link = file->next;
        if (file->shared->handles) return SQLITE_OK;
    }
    fsFileClose(file->file);
    return SQLITE_OK;
}

static int FileRead(sqlite3_file *f, void *buf, int amount, sqlite3_int64 offset) {
    u64 read = 0;
    auto *file = reinterpret_cast<HorizonFile *>(f)->file;
    s64 size = 0;
    if (R_FAILED(fsFileGetSize(file, &size))) return SQLITE_IOERR_READ;
    // Horizon rejects reads whose offset is past EOF; SQLite requires a
    // zero-filled short read in that case.
    if (offset <= size && R_FAILED(fsFileRead(file, offset, buf, amount, FsReadOption_None, &read)))
        return SQLITE_IOERR_READ;
    if (read < static_cast<u64>(amount)) {
        std::memset(static_cast<char *>(buf) + read, 0, amount - read);
        return SQLITE_IOERR_SHORT_READ;
    }
    return SQLITE_OK;
}

static int FileWrite(sqlite3_file *f, const void *buf, int amount, sqlite3_int64 offset) {
    auto *file = reinterpret_cast<HorizonFile *>(f);
#ifdef HORIZON_SQLITE_CRASH_TEST
    // SQLite has finished syncing the rollback journal before its first database write.
    if (file->shared) CrashCheckpoint(1);
#endif
    const Result rc = fsFileWrite(file->file, offset, buf, amount, FsWriteOption_None);
#ifdef HORIZON_SQLITE_CRASH_TEST
    if (crash_checkpoint == 2 && R_SUCCEEDED(rc) && file->shared && ++crash_database_writes == 3)
        CrashCheckpoint(2);
#endif
    if (rc == NotEnoughFreeSpace) return SQLITE_FULL;
    return R_SUCCEEDED(rc) ? SQLITE_OK : SQLITE_IOERR_WRITE;
}

static int FileTruncate(sqlite3_file *f, sqlite3_int64 size) {
    const Result rc = fsFileSetSize(reinterpret_cast<HorizonFile *>(f)->file, size);
    if (rc == NotEnoughFreeSpace) return SQLITE_FULL;
    return R_SUCCEEDED(rc) ? SQLITE_OK : SQLITE_IOERR_TRUNCATE;
}

static int FileSync(sqlite3_file *f, int) {
    auto *file = reinterpret_cast<HorizonFile *>(f);
    if (R_FAILED(fsFileFlush(file->file))) return SQLITE_IOERR_FSYNC;
#ifdef HORIZON_SQLITE_CRASH_TEST
    if (file->shared) CrashCheckpoint(3);
#endif
    return SQLITE_OK;
}

static int FileSize(sqlite3_file *f, sqlite3_int64 *size) {
    s64 file_size = 0;
    const Result rc = fsFileGetSize(reinterpret_cast<HorizonFile *>(f)->file, &file_size);
    *size = file_size;
    return R_SUCCEEDED(rc) ? SQLITE_OK : SQLITE_IOERR_FSTAT;
}

static int FileLock(sqlite3_file *f, int lock) {
    auto *file = reinterpret_cast<HorizonFile *>(f);
    if (!file->shared || file->lock >= lock) return SQLITE_OK;
    const int other = OtherLocks(file);
    if (lock == SQLITE_LOCK_SHARED ? other >= SQLITE_LOCK_PENDING : other >= SQLITE_LOCK_RESERVED)
        return SQLITE_BUSY;
    if (lock == SQLITE_LOCK_EXCLUSIVE && other >= SQLITE_LOCK_SHARED) {
        // Retain PENDING while existing readers finish. New readers must wait.
        file->lock = SQLITE_LOCK_PENDING;
        return SQLITE_BUSY;
    }
    file->lock = lock;
    return SQLITE_OK;
}

static int FileUnlock(sqlite3_file *f, int lock) {
    reinterpret_cast<HorizonFile *>(f)->lock = lock;
    return SQLITE_OK;
}

static int FileCheckReservedLock(sqlite3_file *f, int *reserved) {
    const auto *file = reinterpret_cast<HorizonFile *>(f);
    *reserved = file->shared && (file->lock >= SQLITE_LOCK_RESERVED || OtherLocks(file) >= SQLITE_LOCK_RESERVED);
    return SQLITE_OK;
}

static int FileControl(sqlite3_file *, int, void *) {
    return SQLITE_NOTFOUND;
}

static int FileSectorSize(sqlite3_file *) {
    return JournalSectorSize;
}

static int FileDeviceCharacteristics(sqlite3_file *) {
    return 0;
}

static constexpr sqlite3_io_methods file_methods = {
    .iVersion = 1,
    .xClose = FileClose,
    .xRead = FileRead,
    .xWrite = FileWrite,
    .xTruncate = FileTruncate,
    .xSync = FileSync,
    .xFileSize = FileSize,
    .xLock = FileLock,
    .xUnlock = FileUnlock,
    .xCheckReservedLock = FileCheckReservedLock,
    .xFileControl = FileControl,
    .xSectorSize = FileSectorSize,
    .xDeviceCharacteristics = FileDeviceCharacteristics,
};

static int VfsOpen(sqlite3_vfs *, const char *path, sqlite3_file *file, int flags, int *out_flags) {
    file->pMethods = nullptr;
    // This build keeps temporary databases and statement journals in memory.
    if (flags & SQLITE_OPEN_DELETEONCLOSE) return SQLITE_CANTOPEN;
    Volume *volume;
    const char *relative;
    if (!Resolve(path, &volume, &relative) || R_FAILED(OpenVolume(volume))) return SQLITE_CANTOPEN;
    FsDirEntryType type{};
    const FsPath fs_path(relative);
    Result rc = fsFsGetEntryType(&volume->fs, fs_path.data, &type);
    const bool track_journal = initializing_journal && (flags & SQLITE_OPEN_MAIN_JOURNAL);
    if (rc == NotFound && (flags & SQLITE_OPEN_CREATE)) {
        rc = fsFsCreateFile(&volume->fs, fs_path.data, 0, 0);
        if (R_SUCCEEDED(rc) && track_journal) {
            *initializing_journal = true;
#ifdef HORIZON_SQLITE_CRASH_TEST
            if (crash_checkpoint == FailJournalOpen) {
                crash_checkpoint = 0;
                return SQLITE_CANTOPEN;
            }
#endif
        }
    } else if (R_SUCCEEDED(rc) &&
               (type != FsDirEntryType_File || (flags & SQLITE_OPEN_EXCLUSIVE) || track_journal)) {
        return SQLITE_CANTOPEN;
    }
    if (rc == NotEnoughFreeSpace) return SQLITE_FULL;
    if (R_FAILED(rc)) return SQLITE_CANTOPEN;
    auto *f = reinterpret_cast<HorizonFile *>(file);
    const bool writable = flags & SQLITE_OPEN_READWRITE;
    f->shared = nullptr;
    f->lock = SQLITE_LOCK_NONE;
    if (flags & SQLITE_OPEN_MAIN_DB) {
        if (!writable || std::strlen(path) > MaxDatabasePath) return SQLITE_CANTOPEN;
        const int status = OpenMainFile(f, volume, path, relative);
        if (status != SQLITE_OK) return status;
    } else {
        rc = fsFsOpenFile(&volume->fs, fs_path.data, FileMode(writable), &f->local_file);
        if (R_FAILED(rc)) return SQLITE_CANTOPEN;
        f->file = &f->local_file;
    }
    f->base.pMethods = &file_methods;
    if (out_flags) *out_flags = writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    return SQLITE_OK;
}

static int VfsDelete(sqlite3_vfs *, const char *path, int) {
    // Initialization may only remove the rollback journal it created.
    if (initializing_journal && !*initializing_journal) return SQLITE_IOERR_DELETE;
    Volume *volume;
    const char *relative;
    if (!Resolve(path, &volume, &relative) || R_FAILED(OpenVolume(volume))) return SQLITE_IOERR_DELETE;
    const Result rc = fsFsDeleteFile(&volume->fs, FsPath(relative).data);
    if (R_FAILED(rc) && rc != NotFound) return SQLITE_IOERR_DELETE;
    if (initializing_journal) *initializing_journal = false;
    if (R_FAILED(fsFsCommit(&volume->fs))) return SQLITE_IOERR_DIR_FSYNC;
#ifdef HORIZON_SQLITE_CRASH_TEST
    if (R_SUCCEEDED(rc)) CrashCheckpoint(4);
#endif
    return SQLITE_OK;
}

static int VfsAccess(sqlite3_vfs *, const char *path, int flags, int *exists) {
    *exists = 0;
    Volume *volume;
    const char *relative;
    if (!Resolve(path, &volume, &relative) || R_FAILED(OpenVolume(volume))) return SQLITE_IOERR_ACCESS;
    const FsPath fs_path(relative);
    FsDirEntryType type{};
    Result rc = fsFsGetEntryType(&volume->fs, fs_path.data, &type);
    if (rc == NotFound) return SQLITE_OK;
    if (R_FAILED(rc)) return SQLITE_IOERR_ACCESS;
    if (flags != SQLITE_ACCESS_EXISTS) {
        FsFile file;
        rc = fsFsOpenFile(&volume->fs, fs_path.data, FileMode(flags == SQLITE_ACCESS_READWRITE), &file);
        if (rc == NotFound || rc == PermissionDenied) return SQLITE_OK;
        if (R_FAILED(rc)) return SQLITE_IOERR_ACCESS;
        fsFileClose(&file);
    }
    *exists = 1;
    return SQLITE_OK;
}

static int VfsFullPathname(sqlite3_vfs *, const char *path, int size, char *out) {
    Volume *volume;
    const char *relative;
    if (!Resolve(path, &volume, &relative) || std::strlen(path) + 1 > static_cast<size_t>(size))
        return SQLITE_CANTOPEN;
    std::strcpy(out, path);
    return SQLITE_OK;
}

static int VfsRandomness(sqlite3_vfs *, int size, char *data) {
    randomGet(data, size);
    return size;
}

static int VfsSleep(sqlite3_vfs *, int microseconds) {
    svcSleepThread(static_cast<s64>(microseconds) * 1000);
    return microseconds;
}

static int VfsCurrentTimeInt64(sqlite3_vfs *, sqlite3_int64 *time) {
    timespec now{};
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return SQLITE_ERROR;
    *time = 210866760000000LL + now.tv_sec * 1000LL + now.tv_nsec / 1000000;
    return SQLITE_OK;
}

int sqlite3_os_init() {
    static sqlite3_vfs vfs = {
        .iVersion = 2,
        .szOsFile = sizeof(HorizonFile),
        .mxPathname = 256,
        .zName = "horizon",
        .xOpen = VfsOpen,
        .xDelete = VfsDelete,
        .xAccess = VfsAccess,
        .xFullPathname = VfsFullPathname,
        .xRandomness = VfsRandomness,
        .xSleep = VfsSleep,
        .xCurrentTimeInt64 = VfsCurrentTimeInt64,
    };
    return sqlite3_vfs_register(&vfs, 1);
}

int sqlite3_os_end() { return SQLITE_OK; }
}

namespace {
using namespace kumo::ipc;

using sqlite::Command;
using sqlite::MaxSql;
using sqlite::OpenReason;
using sqlite::OpenResult;
using sqlite::QueryResult;
using sqlite::ResultsTruncated;

static int Authorize(void *, int action, const char *pragma, const char *, const char *, const char *) {
#ifdef HORIZON_SQLITE_CRASH_TEST
    if (action == SQLITE_PRAGMA && std::strcmp(pragma, "integrity_check") == 0) return SQLITE_OK;
#else
    (void)pragma;
#endif
    return action == SQLITE_ATTACH || action == SQLITE_DETACH || action == SQLITE_PRAGMA ? SQLITE_DENY : SQLITE_OK;
}

static void RemoveFailedCreate(FsFileSystem *fs, const FsPath &database, const FsPath &journal,
                               bool journal_created, OpenResult &out) {
    // Keep the journal available for recovery if removing the database fails.
    Result rc = fsFsDeleteFile(fs, database.data);
    if (R_SUCCEEDED(rc) || rc == NotFound) {
        rc = journal_created ? fsFsDeleteFile(fs, journal.data) : 0;
        const Result commit_rc = fsFsCommit(fs);
        if (R_SUCCEEDED(rc) || rc == NotFound) rc = commit_rc;
    }
    if (R_FAILED(rc)) {
        out.reason = OpenReason::FilesystemError;
        out.fs_result = rc;
    }
}

static bool IsJournalName(const char *path, size_t size) {
    constexpr char suffix[] = "-journal";
    constexpr size_t suffix_size = sizeof(suffix) - 1;
    if (size < suffix_size) return false;
    const char *end = path + size - suffix_size;
    for (size_t i = 0; i < suffix_size; ++i) {
        if (std::tolower(static_cast<unsigned char>(end[i])) != suffix[i]) return false;
    }
    return true;
}

static Result FindListedName(FsFileSystem *fs, const FsPath &parent, std::string_view name, bool is_file) {
    FsDir directory{};
    const u32 mode = is_file ? FsDirOpenMode_ReadFiles : FsDirOpenMode_ReadDirs;
    Result rc = fsFsOpenDirectory(fs, parent.data, mode | FsDirOpenMode_NoFileSize, &directory);
    if (R_FAILED(rc)) return rc;

    std::array<FsDirectoryEntry, 8> entries;
    for (;;) {
        s64 count = 0;
        rc = fsDirRead(&directory, &count, entries.size(), entries.data());
        if (R_FAILED(rc)) break;
        if (!count) { rc = NotFound; break; }
        // Use the stored spelling returned by ReadDirectory, including its case.
        if (std::any_of(entries.begin(), entries.begin() + count, [&](const FsDirectoryEntry &entry) {
                return name == std::string_view(entry.name, strnlen(entry.name, sizeof(entry.name)));
            })) break;
    }
    fsDirClose(&directory);
    return rc;
}

static Result ValidateStoredPath(FsFileSystem *fs, std::string_view relative, bool include_file) {
    FsPath parent("/");
    size_t offset = 1;
    relative.remove_prefix(1);
    for (;;) {
        const size_t slash = relative.find('/');
        const bool is_file = slash == std::string_view::npos;
        if (is_file && !include_file) return 0;
        const auto name = relative.substr(0, slash);
        Result rc = FindListedName(fs, parent, name, is_file);
        std::memcpy(parent.data + offset, name.data(), name.size());
        offset += name.size();
        parent.data[offset] = '\0';
        if (rc == NotFound) {
            // If FS accepts an unlisted spelling, it is an alias or case variant.
            FsDirEntryType type{};
            rc = fsFsGetEntryType(fs, parent.data, &type);
            if (R_SUCCEEDED(rc)) return (type == FsDirEntryType_File) == is_file ? InvalidPath : NotFound;
        }
        if (R_FAILED(rc) || is_file) return rc;
        parent.data[offset++] = '/';
        parent.data[offset] = '\0';
        relative.remove_prefix(slash + 1);
    }
}

class Database final : public ServiceObject {
public:
    ~Database() override { sqlite3_close(db_); }
    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override;
private:
    static Result Execute(Database &self, const NoData &, QueryResult &out, Arguments<1, 1> &args);
    static Result OpenPath(Database &self, const NoData &, OpenResult &out, Arguments<1, 0> &args, bool create);
    int Open();
    bool persistent_ = false;
    char path_[MaxDatabasePath + 1]{};
    sqlite3 *db_ = nullptr;
};

Result Database::OpenPath(Database &self, const NoData &, OpenResult &out, Arguments<1, 0> &args, bool create) {
    out = {};
    if (self.db_ || self.persistent_) { out.status = SQLITE_MISUSE; return 0; }
    const auto input = args.In(0);
    const size_t size = input.GetSize();
    if (!size || size > MaxDatabasePath) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::InvalidPath; return 0; }
    char path[MaxDatabasePath + 1]{};
    std::memcpy(path, input.GetPointer(), size);
    Volume *volume; const char *relative;
    if (IsJournalName(path, size) || std::memchr(path, 0, size) || !Resolve(path, &volume, &relative)) {
        out.status = SQLITE_CANTOPEN; out.reason = OpenReason::InvalidPath; return 0;
    }
    Result rc = OpenVolume(volume);
    if (R_FAILED(rc)) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::FilesystemError; out.fs_result = rc; return 0; }
    rc = ValidateStoredPath(&volume->fs, relative, !create);
    if (R_FAILED(rc)) {
        out.status = SQLITE_CANTOPEN;
        out.reason = rc == InvalidPath ? OpenReason::InvalidPath : rc == NotFound && !create ? OpenReason::NotFound : OpenReason::FilesystemError;
        out.fs_result = rc;
        return 0;
    }
    const FsPath fs_path(relative);
    FsPath journal("");
    if (create) {
        FsDirEntryType existing{};
        rc = fsFsGetEntryType(&volume->fs, fs_path.data, &existing);
        if (R_SUCCEEDED(rc)) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::AlreadyExists; return 0; }
        if (rc != NotFound) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::FilesystemError; out.fs_result = rc; return 0; }
        // Never let an old rollback journal be replayed into a newly created file.
        std::snprintf(journal.data, sizeof(journal.data), "%s-journal", relative);
        FsDirEntryType type{};
        rc = fsFsGetEntryType(&volume->fs, journal.data, &type);
        if (R_SUCCEEDED(rc)) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::JournalExists; return 0; }
        if (rc != NotFound) { out.status = SQLITE_CANTOPEN; out.reason = OpenReason::FilesystemError; out.fs_result = rc; return 0; }
        rc = fsFsCreateFile(&volume->fs, fs_path.data, 0, 0);
        if (R_FAILED(rc)) {
            out.status = rc == NotEnoughFreeSpace ? SQLITE_FULL : SQLITE_CANTOPEN;
            out.reason = rc == AlreadyExists ? OpenReason::AlreadyExists : OpenReason::FilesystemError; out.fs_result = rc; return 0;
        }
        rc = ValidateStoredPath(&volume->fs, relative, true);
        if (R_FAILED(rc)) {
            out.status = SQLITE_CANTOPEN;
            out.reason = rc == InvalidPath ? OpenReason::InvalidPath : OpenReason::FilesystemError;
            out.fs_result = rc;
            RemoveFailedCreate(&volume->fs, fs_path, journal, false, out);
            return 0;
        }
    }
    std::memcpy(self.path_, path, size + 1);
    self.persistent_ = true;
    out.status = self.Open();
    bool journal_created = false;
    if (out.status == SQLITE_OK && create) {
        // Force SQLite to write a real database header even before client SQL.
        sqlite3_set_authorizer(self.db_, nullptr, nullptr);
        initializing_journal = &journal_created;
        out.status = sqlite3_exec(self.db_, "PRAGMA user_version=0", nullptr, nullptr, nullptr);
        sqlite3_set_authorizer(self.db_, Authorize, nullptr);
    }
    if (out.status != SQLITE_OK) {
        sqlite3_close(self.db_); self.db_ = nullptr;
        self.persistent_ = false;
    }
    initializing_journal = nullptr;
    if (create && out.status != SQLITE_OK)
        RemoveFailedCreate(&volume->fs, fs_path, journal, journal_created, out);
    return 0;
}

int Database::Open() {
    if (db_) return SQLITE_OK;
    sqlite3 *db = nullptr;
    const int rc = sqlite3_open_v2(persistent_ ? path_ : ":memory:", &db, SQLITE_OPEN_READWRITE |
                                  (persistent_ ? 0 : (SQLITE_OPEN_MEMORY | SQLITE_OPEN_CREATE)) | SQLITE_OPEN_PRIVATECACHE, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_close(db);
        return rc;
    }
    const int foreign_keys_rc = sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, nullptr);
    if (foreign_keys_rc != SQLITE_OK) {
        sqlite3_close(db);
        return foreign_keys_rc;
    }
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    sqlite3_limit(db, SQLITE_LIMIT_COLUMN, 128);
    sqlite3_set_authorizer(db, Authorize, nullptr);
    db_ = db;
    return SQLITE_OK;
}

bool AppendRow(sqlite3_stmt *stmt, unsigned char *output, size_t capacity, QueryResult &result) {
    size_t offset = result.bytes_written;
    const auto append = [&](const void *data, size_t size) {
        if (size > capacity - offset) return false;
        if (size) std::memcpy(output + offset, data, size);
        offset += size;
        return true;
    };

    const u32 columns = sqlite3_column_count(stmt);
    if (!append(&columns, sizeof(columns))) return false;
    for (u32 i = 0; i < columns; ++i) {
        const u32 type = sqlite3_column_type(stmt, i);
        const void *data = nullptr;
        if (type == SQLITE_BLOB) data = sqlite3_column_blob(stmt, i);
        else if (type != SQLITE_NULL) data = sqlite3_column_text(stmt, i);
        const u32 size = sqlite3_column_bytes(stmt, i);
        if (!append(&type, sizeof(type)) || !append(&size, sizeof(size)) || !append(data, size)) return false;
    }
    result.bytes_written = offset;
    ++result.row_count;
    return true;
}

Result Database::Execute(Database &self, const NoData &, QueryResult &out, Arguments<1, 1> &args) {
    const auto input = args.In(0);
    const auto output = args.Out(0);
    const size_t length = input.GetSize();
    // A mapped buffer may be larger than bytes_written can represent.
    const size_t capacity = std::min<size_t>(output.GetSize(), std::numeric_limits<u32>::max());
    if (!length || length > MaxSql)
        return MAKERESULT(Module_Kernel, KernelError_InvalidSize);

    // Snapshot mapped input before parsing. A client can modify its mapping.
    std::array<char, MaxSql + 1> sql;
    std::memcpy(sql.data(), input.GetPointer(), length);
    sql[length] = '\0';
    if (std::memchr(sql.data(), '\0', length)) {
        out.status = SQLITE_MISUSE;
        return 0;
    }

    if (!self.db_) { out.status = SQLITE_MISUSE; return 0; }
    int progress_budget = 256;
    sqlite3_progress_handler(self.db_, 1000, [](void *context) {
        return int(--*static_cast<int *>(context) <= 0);
    }, &progress_budget);

    sqlite3_stmt *stmt = nullptr;
    const char *tail = nullptr;
    out.status = sqlite3_prepare_v2(self.db_, sql.data(), length + 1, &stmt, &tail);
    if (out.status == SQLITE_OK) {
        while (std::isspace(static_cast<unsigned char>(*tail))) ++tail;
        if (*tail || !stmt) {
            out.status = SQLITE_MISUSE;
        } else {
            int rc;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                if (!out.flags && !AppendRow(stmt, output.GetPointer(), capacity, out))
                    out.flags |= ResultsTruncated;
            }
            out.status = rc == SQLITE_DONE ? SQLITE_OK : rc;
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_progress_handler(self.db_, 0, nullptr, nullptr);
    return 0;
}

bool Database::Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) {
    static constexpr CommandOptions mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};
    static constexpr CommandTable commands({
        MakeCommand<Database, NoData, u32, 0, 0,
            [](Database &, const NoData &, u32 &version, Arguments<0, 0> &) -> Result {
                version = sqlite3_libversion_number();
                return 0;
            }>(static_cast<u32>(Command::GetVersion)),
        MakeCommand<Database, NoData, QueryResult, 1, 1, Execute>(static_cast<u32>(Command::Execute), mapped),
        MakeCommand<Database, NoData, OpenResult, 1, 0,
            [](Database &self, const NoData &in, OpenResult &out, Arguments<1, 0> &args) -> Result {
                return OpenPath(self, in, out, args, false);
            }>(static_cast<u32>(Command::OpenExisting), mapped),
        MakeCommand<Database, NoData, OpenResult, 1, 0,
            [](Database &self, const NoData &in, OpenResult &out, Arguments<1, 0> &args) -> Result {
                return OpenPath(self, in, out, args, true);
            }>(static_cast<u32>(Command::Create), mapped),
        MakeCommand<Database, NoData, s32, 0, 0,
            [](Database &self, const NoData &, s32 &status, Arguments<0, 0> &) -> Result {
                status = self.db_ || self.persistent_ ? SQLITE_MISUSE : self.Open();
                return 0;
            }>(static_cast<u32>(Command::OpenMemory)),
#ifdef HORIZON_SQLITE_CRASH_TEST
        MakeCommand<Database, u32, NoData, 0, 0,
            [](Database &, u32 checkpoint, NoData &, auto &) -> Result {
                crash_checkpoint = checkpoint;
                crash_database_writes = 0;
                return 0;
            }>(100),
#endif
    });
    return commands.Dispatch(this, request, reply);
}
}

int main() {
    sqlite3_hard_heap_limit64(12 * 1024 * 1024);
    static ObjectServer server({MaxSessions, MaxSessions, 16});
    const Result rc = server.Register({sqlite::ServiceName, MaxSessions, nullptr, [](void *) { return MakeObject<Database>(); }});
    if (R_FAILED(rc)) diagAbortWithResult(rc);
    constexpr char ready[] = "[sqlite] serving sqlite\n";
    svcOutputDebugString(ready, sizeof(ready) - 1);
    diagAbortWithResult(server.Run());
}
