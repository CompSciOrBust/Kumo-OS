#ifndef KUMO_LOG_H
#define KUMO_LOG_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional. Call after SM initialization, before starting logging threads.
 * Returns true when the process-wide LM session is ready. May be retried
 * after a failed attempt. The session lasts for the lifetime of the process. */
bool logInit(void);

/* Writes directly to svcOutputDebugString until logInit succeeds.
 * Also falls back to the syscall if the LM request fails. */
void logWrite(const char *text, size_t size);

#ifdef __cplusplus
}
#endif

#endif
