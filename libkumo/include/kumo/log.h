#ifndef KUMO_LOG_H
#define KUMO_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <switch.h>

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

/* Requires SM and NPDM access to lm:get, independently of logInit.
 * Serialize reader calls. LM supports one reader session system-wide.
 * Start opens the session and enables capture of new LM text. */
Result logReaderStart(void);

/* Drains captured text into buffer without appending a NUL. Use a 32 KiB
 * buffer to avoid losing text to short reads. A successful empty read
 * returns zero bytes. Both output pointers are required. */
Result logReaderGet(void *buffer, size_t capacity, size_t *size, u32 *drops);

/* Stops capture and closes the session, even if the stop request fails. */
Result logReaderStop(void);

#ifdef __cplusplus
}
#endif

#endif
