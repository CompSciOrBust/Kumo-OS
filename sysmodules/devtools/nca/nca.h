#ifndef KUMO_DEVTOOLS_NCA_H
#define KUMO_DEVTOOLS_NCA_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DEVTOOLS_NCA_OK,
    DEVTOOLS_NCA_INVALID_INPUT,
    DEVTOOLS_NCA_IO_ERROR,
} DevtoolsNcaResult;

/* All four streams must refer to distinct, seekable files. Open program and
 * meta as new empty binary update streams (w+b). The caller owns the streams
 * and must discard both outputs on failure. The program ID comes from NPDM. */
DevtoolsNcaResult devtools_package_nca(FILE *nso, FILE *npdm, uint32_t version,
                                     FILE *program, FILE *meta);

#ifdef __cplusplus
}
#endif
#endif
