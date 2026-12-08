#ifndef KUMO_DEVTOOLS_H
#define KUMO_DEVTOOLS_H

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DevtoolsProtocolVersion = 1,
    DevtoolsKumoLibnx = 2,
    DevtoolsMaxChunk = 64 * 1024,
    DevtoolsMaxArtifact = 4 * 1024 * 1024,
    DevtoolsMaxSource = 256 * 1024,
    DevtoolsMaxObjects = 8
};

typedef struct {
    u32 version, profile, max_chunk, max_artifact, max_source, max_objects;
} DevtoolsCapabilities;

typedef enum {
    DevtoolsCompleted = 0,
    DevtoolsFailed = 1
} DevtoolsStageStatus;

typedef struct {
    u32 status;
    u32 primary, secondary, diagnostics;
} DevtoolsStageOutput;

// Initialize SM first. Each successful initialize needs a matching exit.
// Artifact IDs and registered headers belong to the shared session until released or final exit.
Result devtoolsInitialize(void);
void devtoolsExit(void);
Result devtoolsGetCapabilities(DevtoolsCapabilities *out);

// Write consecutive chunks from offset zero. The final write seals the artifact.
Result devtoolsBeginUpload(u32 size, u32 *id);
Result devtoolsWriteArtifact(u32 id, u32 offset, const void *data, size_t size);
Result devtoolsReadArtifact(u32 id, u32 offset, void *data, size_t size);
Result devtoolsGetArtifactSize(u32 id, u32 *size);
Result devtoolsReleaseArtifact(u32 id);

// Uploads a complete buffer, releasing any partial artifact on error.
Result devtoolsUpload(const void *data, size_t size, u32 *id);
// Reports the required size through size, including on a short-buffer reply.
Result devtoolsDownload(u32 id, void *data, size_t capacity, u32 *size);

// Paths are project-relative for headers and a basename for sources. Both allow up to 63 bytes.
Result devtoolsRegisterHeader(u32 source, const char *path);

// A successful IPC Result delivers a stage status. Release any nonzero returned artifact IDs.
// Compile and link can return a diagnostic artifact even when the stage succeeds.
Result devtoolsCompileC(u32 source, const char *filename, DevtoolsStageOutput *out);
Result devtoolsLinkElf(const u32 *objects, size_t count, DevtoolsStageOutput *out);
Result devtoolsConvertNso(u32 elf, DevtoolsStageOutput *out);
Result devtoolsGenerateNpdm(u32 json, DevtoolsStageOutput *out);
// On success, primary holds the Program NCA and secondary holds the Meta NCA.
Result devtoolsPackageNcas(u32 nso, u32 npdm, u32 version, DevtoolsStageOutput *out);

#ifdef __cplusplus
}
#endif

#endif
