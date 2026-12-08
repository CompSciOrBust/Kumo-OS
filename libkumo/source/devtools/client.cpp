#include <devtools/protocol.hpp>

#include "../session.hpp"
#include <algorithm>
#include <limits>

namespace {
using namespace kumo::devtools;
using kumo::detail::BadInput;
using kumo::detail::BadReply;

constexpr Result NotInitialized = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
Mutex session_mutex;
Service session;
unsigned users;

class SessionLock {
public:
    SessionLock() { mutexLock(&session_mutex); }
    ~SessionLock() { mutexUnlock(&session_mutex); }
    SessionLock(const SessionLock &) = delete;
    SessionLock &operator=(const SessionLock &) = delete;
};

Result Dispatch(Command command, const void *in, u32 in_size, void *out = nullptr,
                u32 out_size = 0, SfDispatchParams params = {}) {
    const SessionLock lock;
    if (!users)
        return NotInitialized;
    return serviceDispatchImpl(&session, command, in, in_size, out, out_size, params);
}

template <class Input>
Result Stage(Command command, const Input &input, DevtoolsStageOutput *out) {
    if (!out)
        return BadInput;
    return Dispatch(command, &input, sizeof(input), out, sizeof(*out));
}

template <size_t N>
bool CopyName(char (&destination)[N], const char *name) {
    const auto text = kumo::detail::BoundedText(name, N - 1);
    if (text.empty() || text.size() >= N)
        return false;
    text.copy(destination, text.size());
    return true;
}
} // namespace

Result devtoolsInitialize(void) {
    const SessionLock lock;
    if (users == std::numeric_limits<unsigned>::max())
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (!users) {
        kumo::detail::LocalSession local;
        Result rc = smGetService(&local.session, ServiceName);
        if (R_FAILED(rc))
            return rc;
        DevtoolsCapabilities caps{};
        rc = serviceDispatchOut(&local.session, GetCapabilities, caps);
        if (R_FAILED(rc))
            return rc;
        if (caps.version != ProtocolVersion || caps.profile != KumoLibnx)
            return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
        session = local.Release();
    }
    ++users;
    return 0;
}

void devtoolsExit(void) {
    const SessionLock lock;
    if (users && --users == 0)
        serviceClose(&session);
}

Result devtoolsGetCapabilities(DevtoolsCapabilities *out) {
    return out ? Dispatch(GetCapabilities, nullptr, 0, out, sizeof(*out)) : BadInput;
}

Result devtoolsBeginUpload(u32 size, u32 *id) {
    if (!id || size == 0 || size > MaxArtifact)
        return BadInput;
    return Dispatch(BeginUpload, &size, sizeof(size), id, sizeof(*id));
}

Result devtoolsWriteArtifact(u32 id, u32 offset, const void *data, size_t size) {
    if (!data || !size || size > MaxChunk)
        return BadInput;
    const ArtifactRange range{id, offset};
    return Dispatch(WriteArtifact, &range, sizeof(range), nullptr, 0, {
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{data, size}},
    });
}

Result devtoolsReadArtifact(u32 id, u32 offset, void *data, size_t size) {
    if (!data || !size || size > MaxChunk)
        return BadInput;
    const ArtifactRange range{id, offset};
    return Dispatch(ReadArtifact, &range, sizeof(range), nullptr, 0, {
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{data, size}},
    });
}

Result devtoolsGetArtifactSize(u32 id, u32 *size) {
    return size ? Dispatch(GetArtifactSize, &id, sizeof(id), size, sizeof(*size)) : BadInput;
}

Result devtoolsReleaseArtifact(u32 id) {
    return Dispatch(ReleaseArtifact, &id, sizeof(id));
}

Result devtoolsUpload(const void *data, size_t size, u32 *id) {
    if (!id || !data || !size || size > MaxArtifact)
        return BadInput;
    u32 artifact = 0;
    Result rc = devtoolsBeginUpload(static_cast<u32>(size), &artifact);
    if (R_FAILED(rc))
        return rc;
    if (!artifact)
        return BadReply;

    auto *bytes = static_cast<const u8 *>(data);
    for (u32 offset = 0; offset < size;) {
        const u32 count = std::min<u32>(MaxChunk, static_cast<u32>(size) - offset);
        rc = devtoolsWriteArtifact(artifact, offset, bytes + offset, count);
        if (R_FAILED(rc)) {
            devtoolsReleaseArtifact(artifact);
            return rc;
        }
        offset += count;
    }
    *id = artifact;
    return 0;
}

Result devtoolsDownload(u32 id, void *data, size_t capacity, u32 *size) {
    if (!size || (!data && capacity))
        return BadInput;
    u32 length = 0;
    Result rc = devtoolsGetArtifactSize(id, &length);
    if (R_FAILED(rc))
        return rc;
    if (!length || length > MaxArtifact)
        return BadReply;
    *size = length;
    if (length > capacity)
        return BadInput;

    auto *bytes = static_cast<u8 *>(data);
    for (u32 offset = 0; offset < length;) {
        const u32 count = std::min(MaxChunk, length - offset);
        rc = devtoolsReadArtifact(id, offset, bytes + offset, count);
        if (R_FAILED(rc))
            return rc;
        offset += count;
    }
    return 0;
}

Result devtoolsRegisterHeader(u32 source, const char *path) {
    HeaderInput input{.source = source};
    if (!CopyName(input.path, path))
        return BadInput;
    return Dispatch(RegisterHeader, &input, sizeof(input));
}

Result devtoolsCompileC(u32 source, const char *filename, DevtoolsStageOutput *out) {
    CompileInput input{.source = source, .profile = KumoLibnx};
    if (!CopyName(input.filename, filename))
        return BadInput;
    return Stage(CompileC, input, out);
}

Result devtoolsLinkElf(const u32 *objects, size_t count, DevtoolsStageOutput *out) {
    if (!objects || !count || count > MaxObjects)
        return BadInput;
    LinkInput input{.profile = KumoLibnx, .count = static_cast<u32>(count)};
    std::copy_n(objects, count, input.objects);
    return Stage(LinkElf, input, out);
}

Result devtoolsConvertNso(u32 elf, DevtoolsStageOutput *out) {
    return Stage(ConvertNso, elf, out);
}

Result devtoolsGenerateNpdm(u32 json, DevtoolsStageOutput *out) {
    return Stage(GenerateNpdm, json, out);
}

Result devtoolsPackageNcas(u32 nso, u32 npdm, u32 version, DevtoolsStageOutput *out) {
    return Stage(PackageNcas, PackageInput{nso, npdm, version}, out);
}
