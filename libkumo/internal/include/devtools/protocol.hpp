#pragma once
#include <kumo/devtools.h>

namespace kumo::devtools {
inline constexpr char ServiceName[] = "devtools";
inline constexpr u32 ProtocolVersion = DevtoolsProtocolVersion;
inline constexpr u32 KumoLibnx = DevtoolsKumoLibnx;
inline constexpr u32 MaxChunk = DevtoolsMaxChunk;
inline constexpr u32 MaxArtifact = DevtoolsMaxArtifact;
inline constexpr u32 MaxSource = DevtoolsMaxSource;
inline constexpr u32 MaxObjects = DevtoolsMaxObjects;

enum Command : u32 {
    GetCapabilities = 0, CompileC = 1, LinkElf = 2, ConvertNso = 3,
    GenerateNpdm = 4, PackageNcas = 5,
    BeginUpload = 6, WriteArtifact = 7, ReadArtifact = 8,
    ReleaseArtifact = 9, GetArtifactSize = 10, RegisterHeader = 11,
};
enum StageStatus : u32 { Completed = DevtoolsCompleted, Failed = DevtoolsFailed };

struct Capabilities : DevtoolsCapabilities {
    static constexpr size_t WireBytes = 24;
};
static_assert(sizeof(Capabilities) == Capabilities::WireBytes);

struct CompileInput {
    static constexpr size_t WireBytes = 72;
    u32 source, profile;
    char filename[64];
};

struct HeaderInput {
    static constexpr size_t WireBytes = 68;
    u32 source;
    char path[64];
};

struct LinkInput {
    static constexpr size_t WireBytes = 40;
    u32 profile, count, objects[MaxObjects];
};

struct PackageInput {
    static constexpr size_t WireBytes = 12;
    u32 nso, npdm, version;
};

struct ArtifactRange {
    static constexpr size_t WireBytes = 8;
    u32 id, offset;
};

struct StageOutput : DevtoolsStageOutput {
    static constexpr size_t WireBytes = 16;
};
static_assert(sizeof(StageOutput) == StageOutput::WireBytes);
}
