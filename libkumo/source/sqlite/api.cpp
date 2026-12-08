#include <kumo/sqlite.hpp>
#include <sqlite/client.hpp>

#include "../session.hpp"
#include <array>
#include <cstring>
#include <memory>
#include <new>

namespace {
using namespace kumo::detail;
enum class OpenMode { Existing, Create, Memory };

Result OpenDatabase(OpenMode mode, std::string_view path, SqliteDatabase *out, SqliteOpenResult *result) {
    if (!out || !result || serviceIsActive(&out->session))
        return BadInput;
    if (mode != OpenMode::Memory &&
        (path.empty() || path.size() > sqlite::MaxDatabasePath || path.find('\0') != std::string_view::npos))
        return BadInput;

    LocalSession local;
    Result rc = sqlite::client::Connect(local.session);
    if (R_FAILED(rc))
        return rc;
    sqlite::OpenResult reply{};
    switch (mode) {
        case OpenMode::Existing: rc = sqlite::client::OpenExisting(local.session, path, reply); break;
        case OpenMode::Create: rc = sqlite::client::Create(local.session, path, reply); break;
        case OpenMode::Memory: rc = sqlite::client::OpenMemory(local.session, reply.status); break;
    }
    if (R_SUCCEEDED(rc)) {
        *result = {reply.status, static_cast<u32>(reply.reason), reply.fs_result};
        if (!reply.status)
            out->session = local.Release();
    }
    return rc;
}

Result Execute(SqliteDatabase *database, std::string_view sql, void *buffer, size_t capacity,
               SqliteQueryResult *out) {
    if (!database || !serviceIsActive(&database->session) || !out || (!buffer && capacity) ||
        sql.empty() || sql.size() > sqlite::MaxSql || sql.find('\0') != std::string_view::npos)
        return BadInput;
    sqlite::QueryResult reply{};
    const Result rc = sqlite::client::Execute(database->session, sql,
        {static_cast<std::byte *>(buffer), capacity}, reply);
    if (R_SUCCEEDED(rc)) {
        if (reply.bytes_written > capacity)
            return BadReply;
        *out = {reply.status, reply.bytes_written, reply.row_count, reply.Truncated()};
    }
    return rc;
}

Result ReadScalar(SqliteDatabase *database, std::string_view sql, std::span<std::byte> buffer,
                  SqliteColumnType type, SqliteColumn &column, SqliteScalarResult &out) {
    SqliteQueryResult query{};
    const Result rc = Execute(database, sql, buffer.data(), buffer.size(), &query);
    if (R_FAILED(rc))
        return rc;
    out = {SqliteScalarOk, query.status, 0};
    if (query.status) {
        out.status = SqliteScalarQueryFailed;
        return 0;
    }

    auto reader = sqliteReadRows(buffer.data(), buffer.size(), &query);
    SqliteRow row{};
    switch (sqliteNextRow(&reader, &row)) {
        case SqliteMalformed: return BadReply;
        case SqliteEnd:
            out.status = query.truncated ? SqliteScalarBufferTooSmall : SqliteScalarNoRow;
            return 0;
        case SqliteReadRow: break;
    }
    if (reader.remaining || query.truncated)
        out.status = SqliteScalarMultipleRows;
    else if (row.column_count != 1)
        out.status = SqliteScalarWrongColumnCount;
    else if (!sqliteNextColumn(&row, &column))
        return BadReply;
    else if (column.type == SqliteNull)
        out.status = SqliteScalarNull;
    else if (column.type != type)
        out.status = SqliteScalarTypeMismatch;
    return 0;
}

bool ColumnBool(const SqliteColumn *column, bool *out) {
    s64 value;
    if (!sqliteColumnGetInteger(column, &value) || (value != 0 && value != 1))
        return false;
    *out = value != 0;
    return true;
}

template <class Number>
Result QueryNumber(SqliteDatabase *database, std::string_view sql, Number *value, SqliteScalarResult *out,
                   SqliteColumnType type, bool (*decode)(const SqliteColumn *, Number *)) {
    if (!value || !out)
        return BadInput;
    std::array<std::byte, 128> wire;
    SqliteColumn column{};
    const Result rc = ReadScalar(database, sql, wire, type, column, *out);
    if (R_SUCCEEDED(rc) && out->status == SqliteScalarOk && !decode(&column, value))
        out->status = SqliteScalarInvalidValue;
    return rc;
}

Result QueryBytes(SqliteDatabase *database, std::string_view sql, void *buffer, size_t capacity,
                  SqliteScalarResult *out, SqliteColumnType type) {
    // A single-column row carries a column count, type, and byte length before the value.
    constexpr size_t header_bytes = 3 * sizeof(u32);
    if (!out || (!buffer && capacity) || capacity > UINT32_MAX - header_bytes)
        return BadInput;

    std::array<std::byte, 128> local;
    std::span<std::byte> wire(local);
    std::unique_ptr<std::byte[]> large;
    const size_t needed = capacity + header_bytes;
    if (needed > wire.size()) {
        large.reset(new (std::nothrow) std::byte[needed]);
        if (!large)
            return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        wire = {large.get(), needed};
    }

    SqliteColumn column{};
    const Result rc = ReadScalar(database, sql, wire, type, column, *out);
    if (R_FAILED(rc) || out->status != SqliteScalarOk)
        return rc;
    const bool text = type == SqliteText;
    if (column.size > capacity || (text && column.size == capacity)) {
        out->status = SqliteScalarBufferTooSmall;
        return 0;
    }
    if (column.size)
        std::memcpy(buffer, column.data, column.size);
    if (text)
        static_cast<char *>(buffer)[column.size] = '\0';
    out->bytes_written = column.size;
    return 0;
}
} // namespace

Result sqliteOpenExisting(const char *path, SqliteDatabase *out, SqliteOpenResult *result) {
    return OpenDatabase(OpenMode::Existing, BoundedText(path, sqlite::MaxDatabasePath), out, result);
}

Result sqliteCreate(const char *path, SqliteDatabase *out, SqliteOpenResult *result) {
    return OpenDatabase(OpenMode::Create, BoundedText(path, sqlite::MaxDatabasePath), out, result);
}

Result sqliteOpenMemory(SqliteDatabase *out, SqliteOpenResult *result) {
    return OpenDatabase(OpenMode::Memory, {}, out, result);
}

void sqliteClose(SqliteDatabase *database) {
    if (database)
        CloseSession(database->session);
}

Result sqliteGetVersion(u32 *out) {
    if (!out)
        return BadInput;
    LocalSession local;
    const Result rc = sqlite::client::Connect(local.session);
    return R_FAILED(rc) ? rc : sqlite::client::GetVersion(local.session, *out);
}

Result sqliteExecute(SqliteDatabase *database, const char *sql, void *buffer, size_t capacity,
                     SqliteQueryResult *out) {
    return Execute(database, BoundedText(sql, sqlite::MaxSql), buffer, capacity, out);
}

Result sqliteExecuteNonQuery(SqliteDatabase *database, const char *sql, SqliteQueryResult *out) {
    return sqliteExecute(database, sql, nullptr, 0, out);
}

Result sqliteQueryInteger(SqliteDatabase *db, const char *sql, s64 *value, SqliteScalarResult *out) {
    return QueryNumber(db, BoundedText(sql, sqlite::MaxSql), value, out, SqliteInteger, sqliteColumnGetInteger);
}

Result sqliteQueryFloat(SqliteDatabase *db, const char *sql, double *value, SqliteScalarResult *out) {
    return QueryNumber(db, BoundedText(sql, sqlite::MaxSql), value, out, SqliteFloat, sqliteColumnGetFloat);
}

Result sqliteQueryBool(SqliteDatabase *db, const char *sql, bool *value, SqliteScalarResult *out) {
    return QueryNumber(db, BoundedText(sql, sqlite::MaxSql), value, out, SqliteInteger, ColumnBool);
}

Result sqliteQueryText(SqliteDatabase *db, const char *sql, char *buffer, size_t capacity, SqliteScalarResult *out) {
    return QueryBytes(db, BoundedText(sql, sqlite::MaxSql), buffer, capacity, out, SqliteText);
}

Result sqliteQueryBlob(SqliteDatabase *db, const char *sql, void *buffer, size_t capacity, SqliteScalarResult *out) {
    return QueryBytes(db, BoundedText(sql, sqlite::MaxSql), buffer, capacity, out, SqliteBlob);
}

Result kumo::Database::OpenExisting(std::string_view path, SqliteOpenResult &out) {
    return OpenDatabase(OpenMode::Existing, path, &handle_, &out);
}

Result kumo::Database::Create(std::string_view path, SqliteOpenResult &out) {
    return OpenDatabase(OpenMode::Create, path, &handle_, &out);
}

Result kumo::Database::Execute(std::string_view sql, std::span<std::byte> buffer, SqliteQueryResult &out) {
    return ::Execute(&handle_, sql, buffer.data(), buffer.size(), &out);
}

Result kumo::Database::QueryInteger(std::string_view sql, s64 &value, SqliteScalarResult &out) {
    return QueryNumber(&handle_, sql, &value, &out, SqliteInteger, sqliteColumnGetInteger);
}

Result kumo::Database::QueryFloat(std::string_view sql, double &value, SqliteScalarResult &out) {
    return QueryNumber(&handle_, sql, &value, &out, SqliteFloat, sqliteColumnGetFloat);
}

Result kumo::Database::QueryBool(std::string_view sql, bool &value, SqliteScalarResult &out) {
    return QueryNumber(&handle_, sql, &value, &out, SqliteInteger, ColumnBool);
}

Result kumo::Database::QueryText(std::string_view sql, std::span<char> buffer, SqliteScalarResult &out) {
    return QueryBytes(&handle_, sql, buffer.data(), buffer.size(), &out, SqliteText);
}

Result kumo::Database::QueryBlob(std::string_view sql, std::span<std::byte> buffer, SqliteScalarResult &out) {
    return QueryBytes(&handle_, sql, buffer.data(), buffer.size(), &out, SqliteBlob);
}
