#ifndef KUMO_NPDMTOOL_H
#define KUMO_NPDMTOOL_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { DEVTOOLS_NPDM_MAX_JSON_SIZE = 64 * 1024 };

/* Build an unsigned NPDM from up to 64 KiB of JSON bytes (without a trailing
 * NUL). On success the caller owns the result and must free it. On failure
 * the output pointer and size are zeroed. */
bool devtools_build_npdm(const char *json, size_t json_size, void **output,
                         size_t *output_size);

#ifdef __cplusplus
}
#endif
#endif
