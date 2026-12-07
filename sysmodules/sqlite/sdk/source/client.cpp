#include <sqlite/client.hpp>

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

    // Keep an error sticky and publish a row only after checking all its columns.
    malformed_ = true;
    if (rows_left_ == 0 || remaining_.size() < sizeof(u32)) return ReadResult::Malformed;
    const u32 count = ReadU32(remaining_);
    const auto columns = remaining_.subspan(sizeof(u32));
    if (count == 0 || count > columns.size() / ColumnHeaderBytes) return ReadResult::Malformed;

    auto tail = columns;
    for (u32 i = 0; i < count; ++i) {
        ColumnView column{};
        if (!ReadColumn(tail, column)) return ReadResult::Malformed;
    }

    --rows_left_;
    if (tail.empty() != (rows_left_ == 0)) return ReadResult::Malformed;
    row.column_count_ = count;
    row.columns_ = columns.first(columns.size() - tail.size());
    remaining_ = tail;
    malformed_ = false;
    return ReadResult::Row;
}

} // namespace sqlite::client
