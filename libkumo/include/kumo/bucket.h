#ifndef KUMO_BUCKET_H
#define KUMO_BUCKET_H

#include <stddef.h>
#include <switch.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    Service session;
} Bucket;

typedef struct {
    u32 major;
    u32 minor;
    u32 max_block;
    u32 max_key;
} BucketProtocol;

typedef struct {
    const char *data;
    size_t size;
} BucketTextView;

typedef struct {
    u64 size;
    BucketTextView key;
    BucketTextView content_type;
    BucketTextView revision;
} BucketObjectInfo;

enum {
    BucketCommitBufferSize = 1811,
    BucketMaxConfigBytes = 64 * 1024,
    BucketMaxKeyBytes = 1024,
    BucketMaxRevisionBytes = 512,
    BucketMaxBlockBytes = 32 * 1024,
    BucketMaxSignedUrlBytes = 32 * 1024,
    BucketMaxSignedHeaderBytes = 64,
};

typedef enum {
    BucketErrorInvalidArgument = 1, BucketErrorAccessDenied, BucketErrorNotFound,
    BucketErrorAlreadyExists, BucketErrorPreconditionFailed, BucketErrorUnsupported,
    BucketErrorResourceExhausted, BucketErrorBufferTooSmall, BucketErrorUnauthenticated,
    BucketErrorUnavailable, BucketErrorTimeout, BucketErrorOutcomeUnknown, BucketErrorInternal
} BucketError;

#define BUCKET_RESULT(error) MAKERESULT(491, (error))
#define BUCKET_RESULT_BUFFER_TOO_SMALL BUCKET_RESULT(BucketErrorBufferTooSmall)

// Pair each successful initialization with bucketExit, after any root calls.
Result bucketInitialize(void);
void bucketExit(void);

// Outputs are valid only on success.
Result bucketGetProtocol(BucketProtocol *out);
// Pass a zero-initialized or closed handle. Close it with bucketClose on success.
Result bucketOpen(const char *name, Bucket *out);
// Accepts a zero-initialized or already closed handle.
void bucketClose(Bucket *bucket);

// Management calls require access to bkt:cfg. JSON is UTF-8 without a terminator.
Result bucketConfigAdd(const char *json, size_t size, bool persistent);
Result bucketConfigRemoveBucket(const char *alias, bool persistent);
// Returns BucketErrorPreconditionFailed if a bucket references this credential.
Result bucketConfigRemoveCredential(const char *alias, bool persistent);

// Text views borrow buffer and contain no NUL terminator.
// required_size may be NULL. It is set on success or on a short buffer.
// Service errors use Result module 491, including BUCKET_RESULT_BUFFER_TOO_SMALL.
Result bucketStat(Bucket *bucket, const char *key, void *buffer, size_t capacity,
                  BucketObjectInfo *out, size_t *required_size);

typedef struct { Service session; } BucketReader;
typedef struct { Service session; } BucketWriter;
typedef struct { u64 offset, length; } BucketReadRange;
typedef enum { BucketReplace, BucketCreateOnly, BucketMatchRevision } BucketWriteCondition;
typedef enum { BucketDownload, BucketUpload, BucketUploadAllowOverwrite } BucketPresignMode;

typedef struct {
    size_t bytes_read;
    bool eof;
} BucketReadResult;

typedef struct {
    BucketTextView next_token;
    const char *entries;
    size_t entries_size;
    u32 remaining;
} BucketPage;

typedef struct {
    BucketTextView url;
    BucketTextView required_header;
} BucketSignedRequest;

// NULL type or prefix and empty revision or token views mean omitted. UINT64_MAX length reads to EOF.
// Metadata and page views borrow their output buffer.
Result bucketBeginRead(Bucket *bucket, const char *key, BucketTextView revision, BucketReadRange range,
                       void *buffer, size_t capacity, BucketObjectInfo *info, BucketReader *out);
Result bucketRead(BucketReader *reader, void *buffer, size_t capacity, BucketReadResult *out);
void bucketReaderClose(BucketReader *reader);
Result bucketBeginWrite(Bucket *bucket, const char *key, const char *type, BucketTextView revision,
                        u64 size, BucketWriteCondition condition, BucketWriter *out);
Result bucketWrite(BucketWriter *writer, const void *data, size_t size);
Result bucketCommit(BucketWriter *writer, void *buffer, size_t capacity, BucketObjectInfo *out,
                    size_t *required_size);
Result bucketAbortWrite(BucketWriter *writer);
void bucketWriterClose(BucketWriter *writer);
// Creates an object containing exactly size bytes. data may be NULL if size is zero.
// Manages its own bucket initialization and handles. Existing objects are preserved.
Result bucketUpload(const char *name, const char *key, const char *type, const void *data, size_t size);
// Downloads the entire object. If it exceeds capacity, returns
// BUCKET_RESULT_BUFFER_TOO_SMALL without writing any payload. Other read failures
// may leave a partial download. The buffer tail beyond the object is untouched.
Result bucketDownload(const char *name, const char *key, void *data, size_t capacity);
Result bucketDelete(Bucket *bucket, const char *key, BucketTextView revision);
Result bucketList(Bucket *bucket, const char *prefix, BucketTextView token, u32 limit,
                  void *buffer, size_t capacity, BucketPage *out, size_t *required_size);
bool bucketPageNext(BucketPage *page, BucketObjectInfo *out);
// On short buffer, the view sizes contain the required capacities.
Result bucketPresign(Bucket *bucket, const char *key, BucketPresignMode mode, u32 seconds,
                     char *url, size_t url_capacity, char *header, size_t header_capacity,
                     BucketSignedRequest *out);

#ifdef __cplusplus
}
#endif

#endif
