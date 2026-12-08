#include <sqlite/client.hpp>
#include <kumo/sqlite.h>
#include <cstdio>
#include <cstring>

extern "C" {
u32 __nx_applet_type = AppletType_None;
void __libnx_initheap() {
    alignas(16) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap; fake_heap_end = heap + sizeof(heap);
}
void __appInit() { if (R_FAILED(smInitialize()) || R_FAILED(fsInitialize())) svcExitProcess(); }
void __appExit() { fsExit(); smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}
namespace {
constexpr int Ok = 0, Busy = 5, CantOpen = 14, Constraint = 19, Misuse = 21;
using sqlite::ColumnType;
using sqlite::OpenReason;
using sqlite::OpenResult;
using sqlite::QueryResult;
using namespace sqlite::client;
int failures = 0;
void Check(const char *name, bool ok) {
    if (!ok) ++failures;
    char text[200]; int n = std::snprintf(text, sizeof(text), "[sqlite_test] %s %s\n", ok ? "PASS" : "FAIL", name);
    svcOutputDebugString(text, n);
}
#ifdef HORIZON_SQLITE_CRASH_TEST
OpenResult OpenExisting(Service *s, const char *path) {
    OpenResult out{};
    if (R_FAILED(sqlite::client::OpenExisting(*s, path, out))) out.status = -1;
    return out;
}
OpenResult Create(Service *s, const char *path) {
    OpenResult out{};
    if (R_FAILED(sqlite::client::Create(*s, path, out))) out.status = -1;
    return out;
}
#endif
#ifndef HORIZON_SQLITE_CRASH_TEST
int Memory(Service *s) {
    s32 status = -1;
    return R_SUCCEEDED(OpenMemory(*s, status)) ? status : -1;
}
#endif
QueryResult Query(Service *s, const char *sql, unsigned char *data, size_t size) {
    QueryResult out{};
    const Result rc = Execute(*s, sql, std::as_writable_bytes(std::span{data, size}), out);
    if (R_FAILED(rc)) out.status = -1;
    if (out.status != Ok) {
        char text[256]; int n = std::snprintf(text, sizeof(text), "[sqlite_test] SQL status=%d cmif=0x%x: %s\n", out.status, rc, sql);
        svcOutputDebugString(text, n);
    }
    return out;
}
void Close(Service *s) { serviceClose(s); svcSleepThread(100000000); }

#ifndef HORIZON_SQLITE_CRASH_TEST
OpenResult OpenExisting(SqliteDatabase *db, const char *path) {
    SqliteOpenResult out{};
    const auto rc = sqliteOpenExisting(path, db, &out);
    return {R_FAILED(rc) ? -1 : out.status, static_cast<OpenReason>(out.reason), out.filesystem_result};
}
OpenResult Create(SqliteDatabase *db, const char *path) {
    SqliteOpenResult out{};
    const auto rc = sqliteCreate(path, db, &out);
    return {R_FAILED(rc) ? -1 : out.status, static_cast<OpenReason>(out.reason), out.filesystem_result};
}
QueryResult Query(SqliteDatabase *db, const char *sql, unsigned char *data, size_t size) {
    SqliteQueryResult out{};
    const auto rc = sqliteExecute(db, sql, data, size, &out);
    return {R_FAILED(rc) ? -1 : out.status, static_cast<u32>(out.bytes_written), out.row_count,
            out.truncated ? sqlite::ResultsTruncated : 0};
}
void Close(SqliteDatabase *db) { sqliteClose(db); svcSleepThread(100000000); }
#endif

#ifdef HORIZON_SQLITE_CRASH_TEST
void CheckCreateRetry(FsFileSystem *sd) {
    constexpr u32 FailJournalOpen = 5;
    constexpr char path[] = "sdmc:/create-retry.db";
    constexpr char database[FS_MAX_PATH] = "/create-retry.db";
    constexpr char journal[FS_MAX_PATH] = "/create-retry.db-journal";
    constexpr Result NotFound = MAKERESULT(2, 1);
    Service service{};
    if (R_FAILED(Connect(service))) {
        Check("connect for create retry", false);
        return;
    }
    const Result armed = serviceDispatchIn(&service, 100, FailJournalOpen);
    Check("arm journal open failure", R_SUCCEEDED(armed));
    if (R_SUCCEEDED(armed)) {
        Check("create fails during journal open", Create(&service, path).status == CantOpen);
        FsDirEntryType type{};
        Check("failed create removes database", fsFsGetEntryType(sd, database, &type) == NotFound);
        Check("failed create removes journal", fsFsGetEntryType(sd, journal, &type) == NotFound);
        Check("retry create on the same session", Create(&service, path).status == Ok);
    }
    Close(&service);
}
#endif

#ifndef HORIZON_SQLITE_CRASH_TEST
bool ColumnEquals(RowView &row, ColumnType type, std::string_view payload) {
    ColumnView column{};
    return row.NextColumn(column) && column.type == type && column.payload.size() == payload.size() &&
           (payload.empty() || std::memcmp(column.payload.data(), payload.data(), payload.size()) == 0);
}

void CheckMalformedOutput() {
    constexpr unsigned char encoded[] = {1, 0, 0, 0, 3, 0, 0, 0, 2, 0, 0, 0, 'x'};
    const auto bytes = std::as_bytes(std::span{encoded});
    RowView row;
    RowReader short_payload(bytes, {Ok, sizeof(encoded), 1, 0});
    Check("decoder rejects a short column payload", short_payload.Next(row) == ReadResult::Malformed);
    RowReader oversize(bytes, {Ok, sizeof(encoded) + 1, 1, 0});
    Check("decoder rejects bytes_written beyond the buffer", oversize.Next(row) == ReadResult::Malformed);
    RowReader wrong_count(bytes, {Ok, 0, 1, 0});
    Check("decoder rejects an inconsistent row count", wrong_count.Next(row) == ReadResult::Malformed);
}

void CheckQueryOutput(Service *s) {
    constexpr u32 BlobSize = 96 * 1024;
    constexpr u32 HeaderSize = 3 * sizeof(u32);
    static unsigned char output[HeaderSize + BlobSize];

    const auto full = Query(s, "SELECT zeroblob(98304)", output, sizeof(output));
    const u32 expected_header[] = {1, 4, BlobSize};
    Check("return a row larger than 64 KiB",
          full.status == Ok && full.flags == 0 && full.row_count == 1 && full.bytes_written == sizeof(output) &&
              std::memcmp(output, expected_header, sizeof(expected_header)) == 0);
    const auto short_buffer = Query(s, "SELECT X'01' UNION ALL SELECT zeroblob(98304)", output, sizeof(output));
    Check("truncation preserves the complete row prefix",
          short_buffer.status == Ok && short_buffer.flags == 1 && short_buffer.row_count == 1 &&
              short_buffer.bytes_written == HeaderSize + 1 && output[HeaderSize] == 1);

    RowView row;
    ColumnView extra{};
    RowReader prefix(std::as_bytes(std::span{output}), short_buffer);
    Check("decode the complete prefix of a truncated result",
          short_buffer.Truncated() && prefix.Next(row) == ReadResult::Row && row.ColumnCount() == 1 &&
          ColumnEquals(row, ColumnType::Blob, "\x01") && !row.NextColumn(extra) &&
          prefix.Next(row) == ReadResult::End);

    const auto mixed = Query(s, "SELECT 42, 1.5, 'hi', X'00FF', NULL, '', X''", output, sizeof(output));
    RowReader rows(std::as_bytes(std::span{output}), mixed);
    Check("decode all SQLite column types and distinguish empty values",
          mixed.status == Ok && rows.Next(row) == ReadResult::Row && row.ColumnCount() == 7 &&
          ColumnEquals(row, ColumnType::Integer, "42") && ColumnEquals(row, ColumnType::Float, "1.5") &&
          ColumnEquals(row, ColumnType::Text, "hi") &&
          ColumnEquals(row, ColumnType::Blob, std::string_view("\x00\xff", 2)) &&
          ColumnEquals(row, ColumnType::Null, "") && ColumnEquals(row, ColumnType::Text, "") &&
          ColumnEquals(row, ColumnType::Blob, "") && !row.NextColumn(extra) &&
          rows.Next(row) == ReadResult::End);
}

template <typename Database>
bool EnforcesForeignKeys(Database *s) {
    unsigned char data[64]{};
    if (Query(s, "BEGIN", data, sizeof(data)).status != Ok) return false;
    const bool enforced =
        Query(s, "CREATE TABLE parent(id INTEGER PRIMARY KEY)", data, sizeof(data)).status == Ok &&
        Query(s, "CREATE TABLE child(parent_id INTEGER REFERENCES parent(id))", data, sizeof(data)).status == Ok &&
        Query(s, "INSERT INTO parent VALUES (1)", data, sizeof(data)).status == Ok &&
        Query(s, "INSERT INTO child VALUES (1)", data, sizeof(data)).status == Ok &&
        Query(s, "INSERT INTO child VALUES (2)", data, sizeof(data)).status == Constraint;
    return Query(s, "ROLLBACK", data, sizeof(data)).status == Ok && enforced;
}
#endif
}
#ifdef HORIZON_SQLITE_CRASH_TEST
int main() {
    FsFileSystem sd{};
    FsFile control{};
    constexpr char control_path[FS_MAX_PATH] = "/crash-phase";
    char phase = 0;
    u64 bytes = 0;
    if (R_FAILED(fsOpenSdCardFileSystem(&sd)) ||
        R_FAILED(fsFsOpenFile(&sd, control_path, FsOpenMode_Read, &control)) ||
        R_FAILED(fsFileRead(&control, 0, &phase, 1, FsReadOption_None, &bytes)) || bytes != 1) {
        Check("read crash control file", false);
        return 1;
    }
    fsFileClose(&control);
    Service service{};
    if (R_FAILED(Connect(service)) || OpenExisting(&service, "sdmc:/crash.db").status != Ok) {
        Check("open crash fixture", false);
        return 1;
    }
    unsigned char output[128]{};
    if (phase >= '1' && phase <= '4') {
        const u32 checkpoint = phase - '0';
        if (R_SUCCEEDED(serviceDispatchIn(&service, 100, checkpoint))) {
            Query(&service, "UPDATE fixture SET payload='new:' || substr(payload, 5)", output, sizeof(output));
        }
        Check("transaction reached crash checkpoint", false);
        return 1;
    }
    if (phase < 'a' || phase > 'd') {
        Check("valid recovery phase", false);
        return 1;
    }
    auto q = Query(&service, "PRAGMA integrity_check", output, sizeof(output));
    constexpr unsigned char ok[] = {1, 0, 0, 0, 3, 0, 0, 0, 2, 0, 0, 0, 'o', 'k'};
    Check("integrity_check", q.status == Ok && q.row_count == 1 && q.bytes_written == sizeof(ok) &&
                                 std::memcmp(output, ok, sizeof(ok)) == 0);
    q = Query(&service,
        "SELECT count(*), sum(payload='old:' || hex(zeroblob(1500))), "
        "sum(payload='new:' || hex(zeroblob(1500))) FROM fixture", output, sizeof(output));
    constexpr unsigned char old_rows[] = {3, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, '1', '2',
        1, 0, 0, 0, 2, 0, 0, 0, '1', '2', 1, 0, 0, 0, 1, 0, 0, 0, '0'};
    constexpr unsigned char new_rows[] = {3, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, '1', '2',
        1, 0, 0, 0, 1, 0, 0, 0, '0', 1, 0, 0, 0, 2, 0, 0, 0, '1', '2'};
    static_assert(sizeof(old_rows) == sizeof(new_rows));
    Check("complete expected transaction state", q.status == Ok && q.row_count == 1 && q.bytes_written == sizeof(old_rows) &&
        std::memcmp(output, phase == 'd' ? new_rows : old_rows, sizeof(old_rows)) == 0);
    Close(&service);
    constexpr char journal[FS_MAX_PATH] = "/crash.db-journal";
    FsDirEntryType type{};
    Check("journal removed", fsFsGetEntryType(&sd, journal, &type) == MAKERESULT(2, 1));
    if (phase == 'a') CheckCreateRetry(&sd);
    fsFsClose(&sd);
    char message[96];
    const int length = std::snprintf(message, sizeof(message),
        "[sqlite_crash] RECOVERED %c failures=%d\n", phase, failures);
    svcOutputDebugString(message, length);
    return failures ? 1 : 0;
}
#else
int main() {
    Service raw{};
    SqliteDatabase a{}, b{}, c{};
    unsigned char data[256]{};
    FsFileSystem sd{};
    if (R_FAILED(fsOpenSdCardFileSystem(&sd))) { Check("mount SD filesystem", false); return 1; }
    if (R_FAILED(Connect(raw))) { Check("connect", false); return 1; }
    u32 version = 0;
    Check("read SQLite version", R_SUCCEEDED(sqliteGetVersion(&version)) && version >= 3000000);
    auto q = Query(&raw, "SELECT 1", data, sizeof(data));
    Check("SQL requires explicit database", q.status == Misuse);
    Check("explicit memory open", Memory(&raw) == Ok);
    CheckQueryOutput(&raw);
    CheckMalformedOutput();
    Check("memory enforces foreign keys", EnforcesForeignKeys(&raw));
    Check("second selection rejected", Memory(&raw) == Misuse);
    q = Query(&raw, "CREATE TABLE t(v)", data, sizeof(data));
    Check("memory SQL", q.status == Ok);
    Close(&raw);
    SqliteOpenResult memory{};
    Check("open fresh memory", R_SUCCEEDED(sqliteOpenMemory(&a, &memory)) && memory.status == Ok);
    q = Query(&a, "SELECT * FROM t", data, sizeof(data));
    Check("memory is private", q.status != Ok);

    SqliteScalarResult scalar{};
    s64 integer = 0;
    double real = 0;
    bool boolean = false;
    char text_value[4]{};
    unsigned char blob[3]{};
    Check("scalar integer", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT 42", &integer, &scalar)) &&
          scalar.status == SqliteScalarOk && integer == 42);
    Check("scalar float", R_SUCCEEDED(sqliteQueryFloat(&a, "SELECT 1.5", &real, &scalar)) &&
          scalar.status == SqliteScalarOk && real == 1.5);
    Check("scalar boolean", R_SUCCEEDED(sqliteQueryBool(&a, "SELECT TRUE", &boolean, &scalar)) &&
          scalar.status == SqliteScalarOk && boolean);
    Check("scalar text is terminated", R_SUCCEEDED(sqliteQueryText(&a, "SELECT 'abc'", text_value, sizeof(text_value), &scalar)) &&
          scalar.status == SqliteScalarOk && scalar.bytes_written == 3 && std::memcmp(text_value, "abc", sizeof(text_value)) == 0);
    Check("scalar blob preserves zeros", R_SUCCEEDED(sqliteQueryBlob(&a, "SELECT X'4100FF'", blob, sizeof(blob), &scalar)) &&
          scalar.status == SqliteScalarOk && scalar.bytes_written == 3 && blob[0] == 0x41 && blob[1] == 0 && blob[2] == 0xff);
    Check("scalar short text buffer", R_SUCCEEDED(sqliteQueryText(&a, "SELECT 'abcd'", text_value, sizeof(text_value), &scalar)) &&
          scalar.status == SqliteScalarBufferTooSmall && std::memcmp(text_value, "abc", sizeof(text_value)) == 0);
    Check("scalar no row", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT 1 WHERE 0", &integer, &scalar)) &&
          scalar.status == SqliteScalarNoRow);
    Check("scalar NULL", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT NULL", &integer, &scalar)) &&
          scalar.status == SqliteScalarNull);
    Check("scalar type mismatch", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT '42'", &integer, &scalar)) &&
          scalar.status == SqliteScalarTypeMismatch);
    Check("scalar rejects non-boolean integer", R_SUCCEEDED(sqliteQueryBool(&a, "SELECT 2", &boolean, &scalar)) &&
          scalar.status == SqliteScalarInvalidValue);
    Check("scalar detects a truncated second row",
          R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT 1 UNION ALL SELECT zeroblob(256)", &integer, &scalar)) &&
          scalar.status == SqliteScalarMultipleRows);
    Check("scalar wrong column count", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT 1, 2", &integer, &scalar)) &&
          scalar.status == SqliteScalarWrongColumnCount);
    Check("scalar preserves SQLite error", R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT * FROM t", &integer, &scalar)) &&
          scalar.status == SqliteScalarQueryFailed && scalar.sqlite_status != Ok);
    Check("create scalar write fixture", Query(&a, "CREATE TABLE scalar_writes(id INTEGER)", data, sizeof(data)).status == Ok);
    Check("scalar oversized result", R_SUCCEEDED(sqliteQueryBlob(&a,
          "INSERT INTO scalar_writes VALUES (1) RETURNING zeroblob(256)", blob, sizeof(blob), &scalar)) &&
          scalar.status == SqliteScalarBufferTooSmall);
    Check("scalar oversized result executes once",
          R_SUCCEEDED(sqliteQueryInteger(&a, "SELECT count(*) FROM scalar_writes", &integer, &scalar)) &&
          scalar.status == SqliteScalarOk && integer == 1);
    Close(&a);
    auto r = OpenExisting(&a, "sdmc:/sqlite-test-missing.db");
    Check("open missing reports missing", r.status == CantOpen && r.reason == OpenReason::NotFound);
    r = Create(&a, "sdmc:/../invalid.db");
    Check("invalid path rejected", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    r = Create(&a, "sdmc:/invalid.db.");
    Check("trailing path dot rejected", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    r = Create(&a, "sdmc:/missing-dir/db.sqlite");
    Check("create in missing directory fails", r.status == CantOpen && r.reason == OpenReason::FilesystemError && r.fs_result != 0);
    constexpr char directory[FS_MAX_PATH] = "/sqlite-test-directory";
    const Result mkdir_rc = fsFsCreateDirectory(&sd, directory);
    Check("prepare test directory", R_SUCCEEDED(mkdir_rc) || mkdir_rc == MAKERESULT(2, 2));
    constexpr char path[] = "sdmc:/sqlite-test-directory/sqlite-integration-test.db";
    r = Create(&a, path);
    bool first = r.status == Ok;
    if (!first) {
        Check("existing database reported", r.status == CantOpen && r.reason == OpenReason::AlreadyExists);
        r = OpenExisting(&a, path);
    }
    Check("create or reopen persistent database", r.status == Ok);
    Check("persistent database enforces foreign keys", EnforcesForeignKeys(&a));
    if (first) {
        q = Query(&a, "CREATE TABLE persisted(value INTEGER)", data, sizeof(data));
        Check("create persistent table", q.status == Ok);
        q = Query(&a, "INSERT INTO persisted VALUES(42)", data, sizeof(data));
        Check("insert persistent row", q.status == Ok);
    }
    constexpr char alias[FS_MAX_PATH] = "/SQLITE~1/SQLITE~1.DB";
    FsDirEntryType type_on_disk{};
    Check("filesystem accepts FAT aliases", R_SUCCEEDED(fsFsGetEntryType(&sd, alias, &type_on_disk)) &&
          type_on_disk == FsDirEntryType_File);
    r = OpenExisting(&b, "sdmc:/SQLITE~1/sqlite-integration-test.db");
    Check("open rejects a parent directory alias", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    r = OpenExisting(&b, "sdmc:/sqlite-test-directory/SQLITE~1.DB");
    Check("open rejects a database filename alias", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    r = OpenExisting(&b, "sdmc:/sqlite-test-directory/SQLITE-INTEGRATION-TEST.DB");
    Check("open rejects a case variant", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    r = Create(&b, "sdmc:/SQLITE~1/alias-create.db");
    Check("create rejects a parent directory alias", r.status == CantOpen && r.reason == OpenReason::InvalidPath);
    constexpr char rejected_create[FS_MAX_PATH] = "/sqlite-test-directory/alias-create.db";
    Check("rejected create leaves no file", fsFsGetEntryType(&sd, rejected_create, &type_on_disk) == MAKERESULT(2, 1));
    Check("second session opens the stored path after rejected aliases", OpenExisting(&b, path).status == Ok);
    Check("third session opens the same database", OpenExisting(&c, path).status == Ok);
    Check("reader begins transaction", Query(&b, "BEGIN", data, sizeof(data)).status == Ok);
    Check("reader acquires shared lock", Query(&b, "SELECT value FROM persisted", data, sizeof(data)).status == Ok);
    Check("writer acquires reserved lock", Query(&a, "BEGIN IMMEDIATE", data, sizeof(data)).status == Ok);
    Check("competing writer gets busy", Query(&c, "BEGIN IMMEDIATE", data, sizeof(data)).status == Busy);
    Check("reader can still read during reservation", Query(&c, "SELECT value FROM persisted", data, sizeof(data)).status == Ok);
    Check("writer updates with reader active", Query(&a, "UPDATE persisted SET value=43", data, sizeof(data)).status == Ok);
    Check("live journal preserves reader snapshot",
          Query(&b, "SELECT value FROM persisted", data, sizeof(data)).status == Ok &&
              std::memcmp(data + 12, "42", 2) == 0);
    Check("commit waits for existing reader", Query(&a, "COMMIT", data, sizeof(data)).status == Busy);
    Check("pending writer blocks new readers", Query(&c, "SELECT value FROM persisted", data, sizeof(data)).status == Busy);
    Close(&b);
    Check("commit retries after reader disconnects", Query(&a, "COMMIT", data, sizeof(data)).status == Ok);
    Check("another pager sees committed value",
          Query(&c, "SELECT value FROM persisted", data, sizeof(data)).status == Ok &&
              std::memcmp(data + 12, "43", 2) == 0);
    Check("restore fixture", Query(&a, "UPDATE persisted SET value=42", data, sizeof(data)).status == Ok);
    Check("writer starts uncommitted transaction", Query(&a, "BEGIN IMMEDIATE", data, sizeof(data)).status == Ok);
    Check("writer makes an uncommitted change", Query(&a, "UPDATE persisted SET value=99", data, sizeof(data)).status == Ok);
    Close(&a);
    Check("writer disconnect releases reservation", Query(&c, "BEGIN IMMEDIATE", data, sizeof(data)).status == Ok);
    Check("writer disconnect rolls back its changes",
          Query(&c, "SELECT value FROM persisted", data, sizeof(data)).status == Ok &&
              std::memcmp(data + 12, "42", 2) == 0);
    Check("end transaction after disconnect", Query(&c, "ROLLBACK", data, sizeof(data)).status == Ok);
    Close(&c);
    r = Create(&a, path);
    Check("create existing does not overwrite", r.status == CantOpen && r.reason == OpenReason::AlreadyExists);
    r = OpenExisting(&a, path);
    Check("reopen after close", r.status == Ok);
    std::memset(data, 0, sizeof(data));
    SqliteQueryResult result{};
    const Result fetched = sqliteExecute(&a, "SELECT value FROM persisted", data, sizeof(data), &result);
    auto rows = sqliteReadRows(data, sizeof(data), &result);
    SqliteRow row{};
    SqliteColumn column{};
    s64 value = 0;
    Check("persisted row survives reopen", R_SUCCEEDED(fetched) && result.status == Ok &&
          result.row_count == 1 && sqliteNextRow(&rows, &row) == SqliteReadRow &&
          row.column_count == 1 && sqliteNextColumn(&row, &column) &&
          sqliteColumnGetInteger(&column, &value) && value == 42);
    Check("begin transaction after reopen", Query(&a, "BEGIN", data, sizeof(data)).status == Ok);
    Check("write after reopen", Query(&a, "UPDATE persisted SET value=99", data, sizeof(data)).status == Ok);
    constexpr char journal[FS_MAX_PATH] = "/sqlite-test-directory/sqlite-integration-test.db-journal";
    Check("journal is beside the database",
          R_SUCCEEDED(fsFsGetEntryType(&sd, journal, &type_on_disk)) &&
              type_on_disk == FsDirEntryType_File);
    Check("roll back after reopen", Query(&a, "ROLLBACK", data, sizeof(data)).status == Ok);
    Close(&a);
    fsFsClose(&sd);
    char text[128]; int n = std::snprintf(text, sizeof(text), "[sqlite_test] COMPLETE failures=%d boot=%s\n", failures, first ? "first" : "repeat");
    svcOutputDebugString(text, n);
    return failures ? 1 : 0;
}
#endif
