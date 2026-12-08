#include <sqlite/client.hpp>
#include <kumo/sqlite.h>
#include <charconv>

namespace sqlite::client {
namespace {

constexpr auto MapIn = SfBufferAttr_HipcMapAlias | SfBufferAttr_In;
constexpr auto MapOut = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;
constexpr size_t ColumnHeaderBytes = 2 * sizeof(u32);

Result OpenPath(Service &session, Command command, std::string_view path, OpenResult &out) {
    return serviceDispatchOut(&session, static_cast<u32>(command), out,
                              .buffer_attrs = {MapIn}, .buffers = {{path.data(), path.size()}});
}

u32 ReadU32(std::span<const std::byte> bytes) {
    return std::to_integer<u32>(bytes[0]) | (std::to_integer<u32>(bytes[1]) << 8) |
           (std::to_integer<u32>(bytes[2]) << 16) | (std::to_integer<u32>(bytes[3]) << 24);
}

bool ReadColumn(std::span<const std::byte> &bytes, ColumnView &column) {
    if (bytes.size() < ColumnHeaderBytes) return false;
    const auto type = static_cast<ColumnType>(ReadU32(bytes));
    const u32 size = ReadU32(bytes.subspan(sizeof(u32)));
    if (type < ColumnType::Integer || type > ColumnType::Null ||
        (type == ColumnType::Null && size != 0) || size > bytes.size() - ColumnHeaderBytes) {
        return false;
    }
    column = {type, bytes.subspan(ColumnHeaderBytes, size)};
    bytes = bytes.subspan(ColumnHeaderBytes + size);
    return true;
}

} // namespace

Result Connect(Service &session) { return smGetService(&session, ServiceName); }

Result GetVersion(Service &session, u32 &version) {
    return serviceDispatchOut(&session, static_cast<u32>(Command::GetVersion), version);
}

Result OpenExisting(Service &session, std::string_view path, OpenResult &out) {
    return OpenPath(session, Command::OpenExisting, path, out);
}

Result Create(Service &session, std::string_view path, OpenResult &out) {
    return OpenPath(session, Command::Create, path, out);
}

Result OpenMemory(Service &session, s32 &sqlite_status) {
    return serviceDispatchOut(&session, static_cast<u32>(Command::OpenMemory), sqlite_status);
}

Result Execute(Service &session, std::string_view sql, std::span<std::byte> output, QueryResult &out) {
    return serviceDispatchOut(&session, static_cast<u32>(Command::Execute), out,
                              .buffer_attrs = {MapIn, MapOut},
                              .buffers = {{sql.data(), sql.size()}, {output.data(), output.size()}});
}

bool RowView::NextColumn(ColumnView &column) { return ReadColumn(columns_, column); }

RowReader::RowReader(std::span<const std::byte> output, const QueryResult &reply)
    : rows_left_(reply.row_count), malformed_(reply.bytes_written > output.size()) {
    if (!malformed_) remaining_ = output.first(reply.bytes_written);
}

ReadResult RowReader::Next(RowView &row) {
    if (malformed_) return ReadResult::Malformed;
    if (rows_left_ == 0 && remaining_.empty()) return ReadResult::End;

    SqliteRowReader reader{remaining_.data(), remaining_.size(), rows_left_, false};
    SqliteRow decoded{};
    const auto result = sqliteNextRow(&reader, &decoded);
    malformed_ = reader.malformed;
    if (result == SqliteReadRow) {
        row.column_count_ = decoded.column_count;
        row.columns_ = {static_cast<const std::byte *>(decoded.columns), decoded.size};
        remaining_ = {static_cast<const std::byte *>(reader.data), reader.size};
        rows_left_ = reader.remaining;
    }
    return static_cast<ReadResult>(result);
}

} // namespace sqlite::client

SqliteRowReader sqliteReadRows(const void *buffer, size_t capacity, const SqliteQueryResult *result) {
    if (!result || result->bytes_written > capacity || (!buffer && result->bytes_written))
        return {nullptr, 0, 0, true};
    return {buffer, result->bytes_written, result->row_count, false};
}

SqliteReadResult sqliteNextRow(SqliteRowReader *reader, SqliteRow *out) {
    using namespace sqlite::client;
    if (!reader || !out || reader->malformed)
        return SqliteMalformed;
    if (!reader->remaining && !reader->size)
        return SqliteEnd;
    reader->malformed = true;
    if (!reader->remaining || reader->size < sizeof(u32) || !reader->data)
        return SqliteMalformed;

    const std::span bytes{static_cast<const std::byte *>(reader->data), reader->size};
    const u32 count = ReadU32(bytes);
    const auto columns = bytes.subspan(sizeof(u32));
    if (!count || count > columns.size() / ColumnHeaderBytes)
        return SqliteMalformed;
    auto tail = columns;
    for (u32 i = 0; i < count; ++i) {
        ColumnView column{};
        if (!ReadColumn(tail, column))
            return SqliteMalformed;
    }
    if (tail.empty() != (reader->remaining == 1))
        return SqliteMalformed;

    *out = {columns.data(), columns.size() - tail.size(), count};
    *reader = {tail.data(), tail.size(), reader->remaining - 1, false};
    return SqliteReadRow;
}

bool sqliteNextColumn(SqliteRow *row, SqliteColumn *out) {
    using namespace sqlite::client;
    if (!row || !out || !row->columns || !row->column_count)
        return false;
    std::span bytes{static_cast<const std::byte *>(row->columns), row->size};
    ColumnView column{};
    if (!ReadColumn(bytes, column))
        return false;
    *out = {static_cast<SqliteColumnType>(column.type), column.payload.data(), column.payload.size()};
    *row = {bytes.data(), bytes.size(), row->column_count - 1};
    return true;
}

namespace {
template <class Number>
bool ColumnNumber(const SqliteColumn *column, SqliteColumnType type, Number *out) {
    if (!column || column->type != type || !column->data || !column->size || !out)
        return false;
    const auto *start = static_cast<const char *>(column->data);
    const auto *end = start + column->size;
    Number value{};
    const auto result = std::from_chars(start, end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        return false;
    *out = value;
    return true;
}
} // namespace

bool sqliteColumnGetInteger(const SqliteColumn *column, s64 *out) {
    return ColumnNumber(column, SqliteInteger, out);
}

bool sqliteColumnGetFloat(const SqliteColumn *column, double *out) {
    return ColumnNumber(column, SqliteFloat, out);
}
