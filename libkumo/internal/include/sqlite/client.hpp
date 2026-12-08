#pragma once

#include <sqlite/protocol.hpp>
#include <switch.h>

#include <span>
#include <string_view>

namespace sqlite::client {

// Initialize SM before connecting. Close the session with serviceClose.
Result Connect(Service &session);
Result GetVersion(Service &session, u32 &version);

// Check the Horizon Result before reading the SQLite status or other reply fields.
Result OpenExisting(Service &session, std::string_view path, OpenResult &out);
Result Create(Service &session, std::string_view path, OpenResult &out);
Result OpenMemory(Service &session, s32 &sqlite_status);
Result Execute(Service &session, std::string_view sql, std::span<std::byte> output, QueryResult &out);

struct ColumnView {
    ColumnType type;
    std::span<const std::byte> payload;
};

class RowView {
public:
    u32 ColumnCount() const { return column_count_; }
    bool NextColumn(ColumnView &column);

private:
    friend class RowReader;
    u32 column_count_{};
    std::span<const std::byte> columns_;
};

enum class ReadResult { Row, End, Malformed };

class RowReader {
public:
    // Read only after successful IPC. Rows and columns borrow the output buffer.
    RowReader(std::span<const std::byte> output, const QueryResult &reply);
    ReadResult Next(RowView &row);

private:
    std::span<const std::byte> remaining_;
    u32 rows_left_;
    bool malformed_;
};

} // namespace sqlite::client
