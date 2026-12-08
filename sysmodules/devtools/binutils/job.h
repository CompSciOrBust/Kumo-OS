#ifndef KUMO_LD_JOB_H
#define KUMO_LD_JOB_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int status;
    size_t allocations_reclaimed;
    size_t streams_reclaimed;
    size_t descriptors_reclaimed;
} LdJobResult;

/* Serial only. The argv array and its strings must remain valid during a job. */
LdJobResult ld_run_job(int argc, char **argv);

bool ld_prepare_sdk(void);
LdJobResult ld_link_sdk(const char *const *inputs, size_t count, const char *output);

#ifdef __cplusplus
}
#endif
#endif
