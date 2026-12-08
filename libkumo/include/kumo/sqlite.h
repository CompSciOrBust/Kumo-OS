#ifndef KUMO_SQLITE_H
#define KUMO_SQLITE_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { Service session; } SqliteDatabase;

typedef struct {
    s32 status;
    u32 reason;
    Result filesystem_result;
} SqliteOpenResult;

typedef struct {
    s32 status;
    size_t bytes_written;
    u32 row_count;
    bool truncated;
} SqliteQueryResult;

// The output database becomes active only if both Result and status succeed.
Result sqliteOpenExisting(const char *path, SqliteDatabase *out, SqliteOpenResult *result);
Result sqliteCreate(const char *path, SqliteDatabase *out, SqliteOpenResult *result);
Result sqliteOpenMemory(SqliteDatabase *out, SqliteOpenResult *result);
void sqliteClose(SqliteDatabase *database);
Result sqliteGetVersion(u32 *out);
Result sqliteExecute(SqliteDatabase *database, const char *sql, void *buffer, size_t capacity,
                     SqliteQueryResult *out);
// Executes once and discards returned rows. Inspect out->truncated for row-producing statements.
Result sqliteExecuteNonQuery(SqliteDatabase *database, const char *sql, SqliteQueryResult *out);

typedef enum {
    SqliteScalarOk, SqliteScalarNoRow, SqliteScalarNull, SqliteScalarMultipleRows,
    SqliteScalarWrongColumnCount, SqliteScalarTypeMismatch, SqliteScalarInvalidValue,
    SqliteScalarBufferTooSmall, SqliteScalarQueryFailed
} SqliteScalarStatus;

typedef struct {
    SqliteScalarStatus status;
    s32 sqlite_status;
    size_t bytes_written;  // Text or blob bytes on success. Excludes the text terminator.
} SqliteScalarResult;

// Executes once. Read the scalar status only after a successful IPC Result.
// The value is valid only on SqliteScalarOk. Types are checked without coercion.
Result sqliteQueryInteger(SqliteDatabase *database, const char *sql, s64 *value, SqliteScalarResult *out);
Result sqliteQueryFloat(SqliteDatabase *database, const char *sql, double *value, SqliteScalarResult *out);
// SQLite represents booleans as integers. Only 0 and 1 are accepted.
Result sqliteQueryBool(SqliteDatabase *database, const char *sql, bool *value, SqliteScalarResult *out);
// Text capacity includes a trailing NUL. Blobs can contain any bytes.
Result sqliteQueryText(SqliteDatabase *database, const char *sql, char *buffer, size_t capacity,
                       SqliteScalarResult *out);
Result sqliteQueryBlob(SqliteDatabase *database, const char *sql, void *buffer, size_t capacity,
                       SqliteScalarResult *out);

typedef enum { SqliteInteger = 1, SqliteFloat, SqliteText, SqliteBlob, SqliteNull } SqliteColumnType;
typedef enum { SqliteReadRow, SqliteEnd, SqliteMalformed } SqliteReadResult;

typedef struct {
    const void *data;
    size_t size;
    u32 remaining;
    bool malformed;
} SqliteRowReader;

typedef struct {
    const void *columns;
    size_t size;
    u32 column_count;
} SqliteRow;

typedef struct {
    SqliteColumnType type;
    const void *data;
    size_t size;
} SqliteColumn;

// Readers and column views borrow the buffer returned by sqliteExecute.
SqliteRowReader sqliteReadRows(const void *buffer, size_t capacity, const SqliteQueryResult *result);
SqliteReadResult sqliteNextRow(SqliteRowReader *reader, SqliteRow *out);
bool sqliteNextColumn(SqliteRow *row, SqliteColumn *out);
bool sqliteColumnGetInteger(const SqliteColumn *column, s64 *out);
bool sqliteColumnGetFloat(const SqliteColumn *column, double *out);

#ifdef __cplusplus
}
#endif

#endif
