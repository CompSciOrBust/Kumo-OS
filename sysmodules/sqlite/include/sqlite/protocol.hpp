#pragma once

#include <cstddef>
#include <cstdint>

namespace sqlite {

inline constexpr char ServiceName[] = "sqlite";
inline constexpr std::size_t MaxSql = 16 * 1024;
inline constexpr std::size_t MaxDatabasePath = 220; // Leaves room for the journal suffix.
inline constexpr std::uint32_t ResultsTruncated = 1;

enum class Command : std::uint32_t {
    GetVersion = 0,
    Execute = 1,
    OpenExisting = 2,
    Create = 3,
    OpenMemory = 4,
};

enum class OpenReason : std::uint32_t {
    None = 0,
    InvalidPath = 1,
    AlreadyExists = 2,
    NotFound = 3,
    FilesystemError = 4,
    JournalExists = 5,
};

enum class ColumnType : std::uint32_t {
    Integer = 1,
    Float = 2,
    Text = 3,
    Blob = 4,
    Null = 5,
};

struct OpenResult {
    static constexpr std::size_t WireBytes = 12;
    std::int32_t status;
    OpenReason reason;
    std::uint32_t fs_result;
};

struct QueryResult {
    static constexpr std::size_t WireBytes = 16;
    std::int32_t status;
    std::uint32_t bytes_written;
    std::uint32_t row_count;
    std::uint32_t flags;

    bool Truncated() const { return (flags & ResultsTruncated) != 0; }
};

static_assert(sizeof(OpenResult) == OpenResult::WireBytes);
static_assert(sizeof(QueryResult) == QueryResult::WireBytes);

} // namespace sqlite
