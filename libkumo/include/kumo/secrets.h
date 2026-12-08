#ifndef KUMO_SECRETS_H
#define KUMO_SECRETS_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    Service operation;
    Event ready;
} SecretRequest;

typedef enum {
    SecretsOk, SecretsInvalidArgument, SecretsNotFound, SecretsBusy, SecretsPending,
    SecretsBufferTooSmall, SecretsAccessDenied, SecretsVersionUnavailable, SecretsUnavailable,
    SecretsInvalidResponse, SecretsTooLarge, SecretsExpired, SecretsConsumed
} SecretsStatus;

typedef struct {
    SecretsStatus status;
    size_t bytes_written;
    size_t required_bytes;
} SecretReadResult;

// Pass a zero-initialized or closed request. The event remains owned by the request.
Result secretsBeginGet(const char *alias, SecretRequest *out);
Event *secretsGetEvent(SecretRequest *request);
Result secretsWait(SecretRequest *request, u64 timeout_ns);
Result secretsRead(SecretRequest *request, void *buffer, size_t capacity, SecretReadResult *out);
void secretsClose(SecretRequest *request);
// For a same-operation short-buffer retry, use secretsBeginGet and secretsRead.
Result secretsGet(const char *alias, void *buffer, size_t capacity, u64 timeout_ns, SecretReadResult *out);
// Appends a NUL on SecretsOk. bytes_written excludes it and required_bytes includes it.
// Embedded NUL bytes produce SecretsInvalidResponse and the copied bytes are cleared.
Result secretsGetText(const char *alias, char *buffer, size_t capacity, u64 timeout_ns, SecretReadResult *out);

typedef struct {
    u32 major, minor, max_alias_bytes, max_value_bytes;
} SecretsProtocol;
Result secretsGetProtocol(SecretsProtocol *out);

#ifdef __cplusplus
}
#endif

#endif
