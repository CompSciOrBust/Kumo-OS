#pragma once

#include <kumo/sqlite.h>
#include <kumo/detail_handle.hpp>
#include <span>
#include <string_view>

namespace kumo {
class ColumnView {
public:
    SqliteColumnType Type() const { return column_.type; }
    bool IsNull() const { return Type() == SqliteNull; }
    bool Integer(s64 &out) const { return sqliteColumnGetInteger(&column_, &out); }
    bool Float(double &out) const { return sqliteColumnGetFloat(&column_, &out); }
    bool Text(std::string_view &out) const {
        if (Type() != SqliteText)
            return false;
        out = column_.size ? std::string_view(static_cast<const char *>(column_.data), column_.size) :
                             std::string_view{};
        return true;
    }
    bool Blob(std::span<const std::byte> &out) const {
        if (Type() != SqliteBlob)
            return false;
        out = {static_cast<const std::byte *>(column_.data), column_.size};
        return true;
    }

private:
    friend class RowView;
    SqliteColumn column_{};
};

class RowView {
public:
    u32 ColumnCount() const { return row_.column_count; }
    bool NextColumn(ColumnView &out) { return sqliteNextColumn(&row_, &out.column_); }
private:
    friend class RowReader;
    SqliteRow row_{};
};

class RowReader {
public:
    RowReader(std::span<const std::byte> buffer, const SqliteQueryResult &result)
        : reader_(sqliteReadRows(buffer.data(), buffer.size(), &result)) {}
    SqliteReadResult Next(RowView &out) { return sqliteNextRow(&reader_, &out.row_); }
private:
    SqliteRowReader reader_;
};

class Database : private detail::OwnedHandle<SqliteDatabase, sqliteClose> {
public:
    void Close() { sqliteClose(&handle_); }
    Result OpenExisting(std::string_view path, SqliteOpenResult &out);
    Result Create(std::string_view path, SqliteOpenResult &out);
    Result OpenMemory(SqliteOpenResult &out) { return sqliteOpenMemory(&handle_, &out); }
    Result Execute(std::string_view sql, std::span<std::byte> buffer, SqliteQueryResult &out);
    Result ExecuteNonQuery(std::string_view sql, SqliteQueryResult &out) { return Execute(sql, {}, out); }
    Result QueryInteger(std::string_view sql, s64 &value, SqliteScalarResult &out);
    Result QueryFloat(std::string_view sql, double &value, SqliteScalarResult &out);
    Result QueryBool(std::string_view sql, bool &value, SqliteScalarResult &out);
    Result QueryText(std::string_view sql, std::span<char> buffer, SqliteScalarResult &out);
    Result QueryBlob(std::string_view sql, std::span<std::byte> buffer, SqliteScalarResult &out);
};
} // namespace kumo
