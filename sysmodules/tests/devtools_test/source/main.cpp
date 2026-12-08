#include <devtools/protocol.hpp>
#include <memory>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <kumo/result.hpp>
#include <vector>

extern "C" {
u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 32 * 1024 * 1024;
void __appInit() {}
void __appExit() {}
}

namespace {
using namespace kumo::devtools;
using Bytes = std::vector<u8>;
constexpr u64 ProgramId = 0x0100000000001000;
constexpr u32 Version = 42;
constexpr Result Invalid = MAKERESULT(Module_Libnx, LibnxError_BadInput);
constexpr Result IoError = MAKERESULT(Module_Libnx, LibnxError_IoError);

void Log(const char *text) {
    svcOutputDebugString(text, std::strlen(text));
}

class Client {
    bool initialized_ = false;

public:
    ~Client() { Close(); }
    void Close() {
        if (initialized_) {
            devtoolsExit();
            initialized_ = false;
        }
    }
    Result Open() {
        // Service launch and the test process can overlap.
        Result rc = 0;
        for (unsigned i = 0; i < 100; ++i) {
            rc = devtoolsInitialize();
            if (R_SUCCEEDED(rc)) {
                initialized_ = true;
                break;
            }
            svcSleepThread(50'000'000);
        }
        return rc;
    }

    Result CapabilitiesCheck() {
        DevtoolsCapabilities caps{};
        KUMO_TRY(devtoolsGetCapabilities(&caps));
        return caps.version == ProtocolVersion && caps.profile == KumoLibnx ? 0 : Invalid;
    }

    Result Upload(const char *path, u32 &id) {
        FILE *file = std::fopen(path, "rb");
        if (!file)
            return IoError;
        if (std::fseek(file, 0, SEEK_END) != 0) {
            std::fclose(file);
            return IoError;
        }
        const long length = std::ftell(file);
        if (length <= 0 || length > MaxArtifact || std::fseek(file, 0, SEEK_SET) != 0) {
            std::fclose(file);
            return IoError;
        }
        const u32 size = static_cast<u32>(length);
        Result rc = devtoolsBeginUpload(size, &id);
        u8 chunk[8 * 1024];
        // Exercise multi-chunk uploads even for small source fixtures.
        const size_t chunk_size = size <= sizeof(chunk) ? 128 : sizeof(chunk);
        for (u32 offset = 0; R_SUCCEEDED(rc) && offset < size;) {
            const size_t count = std::min<size_t>(chunk_size, size - offset);
            if (std::fread(chunk, 1, count, file) != count) {
                rc = IoError;
                break;
            }
            rc = devtoolsWriteArtifact(id, offset, chunk, count);
            offset += count;
        }
        std::fclose(file);
        if (R_FAILED(rc) && id != 0)
            Release(id);
        return rc;
    }

    Result Download(u32 id, Bytes &output) {
        u32 size = 0;
        KUMO_TRY(devtoolsGetArtifactSize(id, &size));
        if (size == 0 || size > MaxArtifact)
            return Invalid;
        output.resize(size);
        return devtoolsDownload(id, output.data(), output.size(), &size);
    }

    Result Release(u32 id) { return devtoolsReleaseArtifact(id); }

    Result Stage(Result transport, const DevtoolsStageOutput &out, bool success = true) {
        if (R_FAILED(transport))
            return transport;
        if (out.diagnostics) {
            Bytes messages;
            KUMO_TRY(Download(out.diagnostics, messages));
            svcOutputDebugString(reinterpret_cast<const char *>(messages.data()), messages.size());
            KUMO_TRY(Release(out.diagnostics));
        }
        return out.status == (success ? Completed : Failed) ? 0 : Invalid;
    }

    Result Compile(const char *path, const char *name, u32 &id, bool success = true) {
        u32 source = 0;
        KUMO_TRY(Upload(path, source));
        DevtoolsStageOutput out{};
        Result rc = Stage(devtoolsCompileC(source, name, &out), out, success);
        const Result released = Release(source);
        if (R_FAILED(rc))
            return rc;
        id = out.primary;
        if (success ? id == 0 : (id != 0 || out.diagnostics == 0))
            return Invalid;
        return released;
    }
};

Result Save(const char *path, const Bytes &bytes) {
    FILE *file = std::fopen(path, "wb");
    if (!file)
        return IoError;
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    return std::fclose(file) == 0 && written ? 0 : IoError;
}

struct Archive {
    NcmContentInfo info{};
    const Bytes &bytes;

    Archive(const Bytes &data, NcmContentType type) : bytes(data) {
        u8 hash[32];
        sha256CalculateHash(hash, data.data(), data.size());
        std::memcpy(info.content_id.c, hash, sizeof(info.content_id.c));
        info.size_low = static_cast<u32>(data.size());
        info.content_type = type;
    }

    Result Register(NcmContentStorage &storage) const {
        bool present = false;
        KUMO_TRY(ncmContentStorageHas(&storage, &present, &info.content_id));
        if (present)
            return Invalid;
        NcmPlaceHolderId placeholder{};
        KUMO_TRY(ncmContentStorageGeneratePlaceHolderId(&storage, &placeholder));
        KUMO_TRY(ncmContentStorageCreatePlaceHolder(&storage, &info.content_id, &placeholder, bytes.size()));
        Result rc = 0;
        for (size_t offset = 0; offset < bytes.size() && R_SUCCEEDED(rc);) {
            const size_t count = std::min<size_t>(MaxChunk, bytes.size() - offset);
            rc = ncmContentStorageWritePlaceHolder(&storage, &placeholder, offset, bytes.data() + offset, count);
            offset += count;
        }
        if (R_SUCCEEDED(rc))
            rc = ncmContentStorageRegister(&storage, &info.content_id, &placeholder);
        if (R_FAILED(rc))
            ncmContentStorageDeletePlaceHolder(&storage, &placeholder);
        return rc;
    }
};

struct ContentSession {
    NcmContentStorage storage{};
    NcmContentMetaDatabase database{};
    bool initialized = false;

    Result Open() {
        KUMO_TRY(ncmInitialize());
        initialized = true;
        KUMO_TRY(ncmOpenContentStorage(&storage, NcmStorageId_BuiltInSystem));
        return ncmOpenContentMetaDatabase(&database, NcmStorageId_BuiltInSystem);
    }

    ~ContentSession() {
        ncmContentMetaDatabaseClose(&database);
        ncmContentStorageClose(&storage);
        if (initialized)
            ncmExit();
    }
};

Result BuildElfs(Client &client, u32 &first, u32 &second) {
    FILE *reference = std::fopen("sdmc:/reference.elf", "rb");
    if (reference) {
        std::fclose(reference);
        u32 object = 0;
        KUMO_TRY(client.Compile("sdmc:/libnx_program.c", "libnx_program.c", object));
        Bytes bytes;
        KUMO_TRY(client.Download(object, bytes));
        KUMO_TRY(client.Release(object));
        KUMO_TRY(Save("sdmc:/tinycc-libnx.o", bytes));
        return client.Upload("sdmc:/reference.elf", first);
    }

    u32 rejected = 0;
    KUMO_TRY(client.Compile("sdmc:/invalid.c", "invalid.c", rejected, false));
    KUMO_TRY(client.Compile("sdmc:/traversal.c", "traversal.c", rejected, false));
    u32 math_header = 0, values_header = 0;
    KUMO_TRY(client.Upload("sdmc:/math.h", math_header));
    if (R_SUCCEEDED(devtoolsRegisterHeader(math_header, "../math.h")))
        return Invalid;
    KUMO_TRY(devtoolsRegisterHeader(math_header, "project/math.h"));
    KUMO_TRY(client.Upload("sdmc:/values.h", values_header));
    if (R_SUCCEEDED(devtoolsRegisterHeader(values_header, "project/math.h")))
        return Invalid;
    KUMO_TRY(devtoolsRegisterHeader(values_header, "project/values.h"));
    {
        Service other{};
        KUMO_TRY(smGetService(&other, ServiceName));
        const auto close = std::unique_ptr<Service, decltype(&serviceClose)>(&other, serviceClose);
        constexpr char source[] = "#include \"project/math.h\"\n";
        const u32 size = sizeof(source) - 1;
        u32 id = 0;
        KUMO_TRY(serviceDispatchInOut(&other, BeginUpload, size, id));
        const ArtifactRange range{id, 0};
        KUMO_TRY(serviceDispatchIn(&other, WriteArtifact, range,
            .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
            .buffers = {{source, size}}));
        const CompileInput input{.source = id, .profile = KumoLibnx, .filename = "isolated.c"};
        DevtoolsStageOutput out{};
        KUMO_TRY(serviceDispatchInOut(&other, CompileC, input, out));
        if (out.status != DevtoolsFailed || out.primary || !out.diagnostics)
            return Invalid;
        // The second session owns its upload and diagnostics until close.
    }

    u32 objects[4]{};
    KUMO_TRY(client.Compile("sdmc:/libnx_program.c", "libnx_program.c", objects[0]));
    KUMO_TRY(client.Compile("sdmc:/no_main.c", "no_main.c", objects[1]));
    KUMO_TRY(client.Compile("sdmc:/libnx_second.c", "libnx_second.c", objects[2]));
    KUMO_TRY(client.Compile("sdmc:/math.c", "math.c", objects[3]));
    KUMO_TRY(client.Release(values_header));
    KUMO_TRY(client.Compile("sdmc:/math.c", "math.c", rejected, false));
    KUMO_TRY(client.Release(math_header));

    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < 3; ++i) {
            DevtoolsStageOutput elf{};
            const bool success = i != 1;
            const u32 inputs[] = {objects[i], objects[3]};
            KUMO_TRY(client.Stage(devtoolsLinkElf(inputs, i == 2 ? 2 : 1, &elf), elf, success));
            if (success ? elf.primary == 0 : (elf.primary != 0 || elf.diagnostics == 0))
                return Invalid;
            if (success && round < 2)
                KUMO_TRY(client.Release(elf.primary));
            else if (success)
                (i == 0 ? first : second) = elf.primary;
        }
        Log("[devtools-test] success/failure/success through LinkElf\n");
    }
    for (u32 object : objects)
        KUMO_TRY(client.Release(object));
    return 0;
}

Result InstallAndLaunch(const Bytes &program, const Bytes &meta, u64 program_id) {
    // This fixture owns its program ID and version. Build the installed NCM
    // record from the two freshly generated single-content archives.
    ContentSession session;
    KUMO_TRY(session.Open());
    NcmContentMetaKey latest{};
    const Result lookup = ncmContentMetaDatabaseGetLatestContentMetaKey(&session.database, &latest, program_id);
    if (R_SUCCEEDED(lookup) || R_VALUE(lookup) != MAKERESULT(5, 7))
        return R_SUCCEEDED(lookup) ? Invalid : lookup;

    const Archive executable(program, NcmContentType_Program), metadata(meta, NcmContentType_Meta);
    KUMO_TRY(executable.Register(session.storage));
    Result rc = metadata.Register(session.storage);
    if (R_FAILED(rc)) {
        ncmContentStorageDelete(&session.storage, &executable.info.content_id);
        return rc;
    }

    const NcmContentMetaKey key{.id = program_id, .version = Version, .type = NcmContentMetaType_SystemProgram,
                                .install_type = NcmContentInstallType_Full};
    const struct {
        NcmContentMetaHeader header;
        NcmContentInfo contents[2];
    } installed{{.content_count = 2}, {metadata.info, executable.info}};
    rc = ncmContentMetaDatabaseSet(&session.database, &key, &installed, sizeof(installed));
    if (R_FAILED(rc)) {
        ncmContentStorageDelete(&session.storage, &metadata.info.content_id);
        ncmContentStorageDelete(&session.storage, &executable.info.content_id);
        return rc;
    }
    KUMO_TRY(ncmContentMetaDatabaseCommit(&session.database));
    Log("[devtools-test] registered NCAs\n");

    KUMO_TRY(pmshellInitialize());
    const NcmProgramLocation location{.program_id = program_id, .storageID = NcmStorageId_BuiltInSystem};
    u64 process_id = 0;
    rc = pmshellLaunchProgram(0, &location, &process_id);
    pmshellExit();
    if (R_FAILED(rc))
        return rc;
    return process_id != 0 ? 0 : Invalid;
}

Result PackageAndLaunch(Client &client, u32 elf, const char *descriptor_path,
                        u64 program_id, bool save_outputs) {
    DevtoolsStageOutput nso{}, npdm{}, archives{};
    KUMO_TRY(client.Stage(devtoolsConvertNso(elf, &nso), nso));
    KUMO_TRY(client.Release(elf));

    u32 json = 0;
    KUMO_TRY(client.Upload(descriptor_path, json));
    {
        Service other{};
        KUMO_TRY(smGetService(&other, ServiceName));
        u32 size = 0;
        const Result rc = serviceDispatchInOut(&other, GetArtifactSize, json, size);
        serviceClose(&other);
        if (rc != Invalid)
            return Invalid;
    }
    KUMO_TRY(client.Stage(devtoolsGenerateNpdm(json, &npdm), npdm));
    KUMO_TRY(client.Release(json));
    KUMO_TRY(client.Stage(devtoolsPackageNcas(nso.primary, npdm.primary, Version, &archives), archives));
    Log("[devtools-test] compiled and packaged through IPC\n");

    Bytes main, descriptor, program, meta;
    KUMO_TRY(client.Download(nso.primary, main));
    KUMO_TRY(client.Download(npdm.primary, descriptor));
    KUMO_TRY(client.Download(archives.primary, program));
    KUMO_TRY(client.Download(archives.secondary, meta));
    if (save_outputs) {
        KUMO_TRY(Save("sdmc:/main", main));
        KUMO_TRY(Save("sdmc:/main.npdm", descriptor));
        KUMO_TRY(Save("sdmc:/program.nca", program));
        KUMO_TRY(Save("sdmc:/meta.nca", meta));
    }
    KUMO_TRY(client.Release(nso.primary));
    KUMO_TRY(client.Release(npdm.primary));
    KUMO_TRY(client.Release(archives.primary));
    KUMO_TRY(client.Release(archives.secondary));
    return InstallAndLaunch(program, meta, program_id);
}

Result Run() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    if (config.X[0] != 0 || config.X[1] == 0)
        return Invalid;
    hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
    KUMO_TRY(smInitialize());
    KUMO_TRY(fsInitialize());
    KUMO_TRY(fsdevMountSdmc());
    Client client;
    KUMO_TRY(client.Open());
    KUMO_TRY(client.CapabilitiesCheck());
    Log("[devtools-test] connected\n");

    // Closing one reference must preserve the shared session and its artifacts.
    Bytes test_data(DevtoolsMaxChunk + 1, 0x5a);
    u32 shared = 0, size = 0;
    KUMO_TRY(devtoolsUpload(test_data.data(), test_data.size(), &shared));
    KUMO_TRY(devtoolsInitialize());
    devtoolsExit();
    u8 short_buffer = 0;
    if (devtoolsDownload(shared, &short_buffer, sizeof(short_buffer), &size) != Invalid ||
        size != test_data.size())
        return Invalid;
    Bytes round_trip;
    KUMO_TRY(client.Download(shared, round_trip));
    if (round_trip != test_data)
        return Invalid;
    KUMO_TRY(devtoolsReleaseArtifact(shared));

    u32 first = 0, second = 0;
    KUMO_TRY(BuildElfs(client, first, second));
    KUMO_TRY(PackageAndLaunch(client, first, "sdmc:/program.json", ProgramId, true));
    if (second)
        KUMO_TRY(PackageAndLaunch(client, second, "sdmc:/second.json", ProgramId + 1, false));
    client.Close();
    DevtoolsCapabilities caps{};
    if (devtoolsGetCapabilities(&caps) != MAKERESULT(Module_Libnx, LibnxError_NotInitialized))
        return Invalid;
    return 0;
}
}

int main() {
    const Result rc = Run();
    if (R_SUCCEEDED(rc)) {
        Log("[devtools-test] PASS\n");
        return 0;
    }
    char message[80];
    std::snprintf(message, sizeof(message), "[devtools-test] FAIL 0x%08x\n", rc);
    Log(message);
    return 1;
}
