#include <devtools/protocol.hpp>
#include "elf2nso.h"
#include "libtcc.h"
#include "job.h"
#include "nca.h"
#include "npdmtool.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>
#include <kumo/result.hpp>
#include <memory>
#include <unistd.h>

extern "C" {
void kumo_tcc_set_project_include(TCCState *, void *,
                                  int (*lookup)(void *, const char *, const char **));

u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 128 * 1024 * 1024;
void __appInit() {}
void __appExit() {}
}

namespace {
using namespace kumo::ipc;
using namespace kumo::devtools;

constexpr Result Invalid = MAKERESULT(Module_Libnx, LibnxError_BadInput);
constexpr Result IoError = MAKERESULT(Module_Libnx, LibnxError_IoError);
constexpr Result NoSpace = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
constexpr size_t ArtifactSlots = 16;
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;

struct Artifact {
    u32 id = 0, size = 0, written = 0;
    char path[96]{};
    char header_name[sizeof(HeaderInput::path)]{};
    std::unique_ptr<char[]> header;

    ~Artifact() { Reset(); }
    void Reset() {
        if (path[0])
            std::remove(path);
        path[0] = '\0';
        header_name[0] = '\0';
        header.reset();
        id = size = written = 0;
    }
    File Open(const char *mode) const { return File(std::fopen(path, mode), std::fclose); }
};

struct Diagnostic {
    char text[2048]{};
    size_t size = 0;

    static void Append(void *context, const char *message) {
        auto &self = *static_cast<Diagnostic *>(context);
        const size_t space = sizeof(self.text) - self.size;
        if (space <= 1)
            return;
        const size_t count = strnlen(message, space - 1);
        std::memcpy(self.text + self.size, message, count);
        self.size += count;
        self.text[self.size++] = '\n';
    }
};

class Devtools final : public ServiceObject {
    std::array<Artifact, ArtifactSlots> artifacts_{};
    u32 next_id_ = 1;

    Artifact *Find(u32 id, bool complete = true) {
        if (id == 0)
            return nullptr;
        for (auto &item : artifacts_)
            if (item.id == id && (!complete || item.size == item.written))
                return &item;
        return nullptr;
    }

    Result Create(u32 size, Artifact *&artifact) {
        static u64 sequence = 0; // ObjectServer dispatches on one thread.
        if (size > MaxArtifact)
            return Invalid;
        for (auto &item : artifacts_) {
            if (item.id != 0)
                continue;
            if (next_id_ == 0)
                return NoSpace;
            char path[sizeof(item.path)];
            std::snprintf(path, sizeof(path), "sdmc:/.devtools-%016llx-%016llx.bin",
                          static_cast<unsigned long long>(svcGetSystemTick()),
                          static_cast<unsigned long long>(++sequence));
            int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
            if (fd < 0)
                return IoError;
            if (close(fd) != 0) {
                std::remove(path);
                return IoError;
            }
            std::strcpy(item.path, path);
            item.id = next_id_++;
            item.size = size;
            artifact = &item;
            return 0;
        }
        return NoSpace;
    }

    static bool Seal(Artifact &artifact) {
        auto file = artifact.Open("rb");
        if (!file || std::fseek(file.get(), 0, SEEK_END) != 0)
            return false;
        const long size = std::ftell(file.get());
        if (size <= 0 || size > MaxArtifact)
            return false;
        artifact.size = artifact.written = static_cast<u32>(size);
        return true;
    }

    Result Finish(Artifact &artifact, bool ok, StageOutput &out, Diagnostic *diagnostic = nullptr) {
        if (diagnostic && diagnostic->size) {
            Artifact *log = nullptr;
            if (R_SUCCEEDED(Create(static_cast<u32>(diagnostic->size), log))) {
                auto file = log->Open("wb");
                if (file && std::fwrite(diagnostic->text, 1, diagnostic->size, file.get()) == diagnostic->size &&
                    std::fclose(file.release()) == 0) {
                    log->written = log->size;
                    out.diagnostics = log->id;
                } else {
                    file.reset();
                    log->Reset();
                }
            }
        }
        if (ok && Seal(artifact)) {
            out.status = Completed;
            out.primary = artifact.id;
        } else {
            artifact.Reset();
            out.status = Failed;
        }
        return 0;
    }

    Result Write(const ArtifactRange &range, InBuffer input) {
        auto *artifact = Find(range.id, false);
        const size_t size = input.GetSize();
        if (!artifact || !size || size > MaxChunk || range.offset != artifact->written ||
            size > artifact->size - artifact->written)
            return Invalid;
        auto file = artifact->Open("r+b");
        if (!file || std::fseek(file.get(), range.offset, SEEK_SET) != 0 ||
            std::fwrite(input.GetPointer(), 1, size, file.get()) != size ||
            std::fclose(file.release()) != 0)
            return IoError;
        artifact->written += static_cast<u32>(size);
        return 0;
    }

    Result Read(const ArtifactRange &range, OutBuffer output) {
        auto *artifact = Find(range.id);
        const size_t size = output.GetSize();
        if (!artifact || !size || size > MaxChunk || range.offset > artifact->size ||
            size > artifact->size - range.offset)
            return Invalid;
        auto file = artifact->Open("rb");
        if (!file || std::fseek(file.get(), range.offset, SEEK_SET) != 0 ||
            std::fread(output.GetPointer(), 1, size, file.get()) != size)
            return IoError;
        return 0;
    }

    static bool ValidName(const char *name, size_t size, bool allow_directories) {
        size_t start = 0;
        for (size_t i = 0; i <= size; ++i) {
            const char c = name[i];
            if (i == size || (allow_directories && c == '/')) {
                const size_t length = i - start;
                if (!length || (length == 1 && name[start] == '.') ||
                    (length == 2 && name[start] == '.' && name[start + 1] == '.'))
                    return false;
                start = i + 1;
            } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
                return false;
            }
        }
        return true;
    }

    static int LookupHeader(void *context, const char *path, const char **data) {
        auto &self = *static_cast<Devtools *>(context);
        for (const auto &artifact : self.artifacts_) {
            if (artifact.header && std::strcmp(artifact.header_name, path) == 0) {
                *data = artifact.header.get();
                return static_cast<int>(artifact.size);
            }
        }
        return -1;
    }

    Result RegisterProjectHeader(const HeaderInput &in) {
        auto *source = Find(in.source);
        const size_t size = strnlen(in.path, sizeof(in.path));
        if (!source || source->header || !source->size || source->size > MaxSource ||
            size == sizeof(in.path) || !ValidName(in.path, size, true))
            return Invalid;
        const char *existing = nullptr;
        if (LookupHeader(this, in.path, &existing) >= 0)
            return Invalid;
        auto data = std::unique_ptr<char[]>(new (std::nothrow) char[source->size]);
        if (!data)
            return NoSpace;
        auto file = source->Open("rb");
        if (!file || std::fread(data.get(), 1, source->size, file.get()) != source->size)
            return IoError;
        if (std::memchr(data.get(), 0, source->size))
            return Invalid;
        std::memcpy(source->header_name, in.path, size + 1);
        source->header = std::move(data);
        return 0;
    }

    Result Compile(const CompileInput &in, StageOutput &out) {
        auto *source = Find(in.source);
        const size_t name_size = strnlen(in.filename, sizeof(in.filename));
        if (!source || !source->size || source->size > MaxSource ||
            in.profile != KumoLibnx || !name_size || name_size == sizeof(in.filename))
            return Invalid;
        if (!ValidName(in.filename, name_size, false))
            return Invalid;
        auto file = source->Open("rb");
        auto text = std::unique_ptr<char[]>(new (std::nothrow) char[source->size + 80]);
        if (!text)
            return NoSpace;
        const size_t prefix = std::snprintf(text.get(), 80, "#line 1 \"%s\"\n", in.filename);
        if (!file || std::fread(text.get() + prefix, 1, source->size, file.get()) != source->size)
            return IoError;
        if (std::memchr(text.get() + prefix, 0, source->size))
            return Invalid;
        text[prefix + source->size] = '\0';

        Artifact *artifact = nullptr;
        KUMO_TRY(Create(0, artifact));
        Diagnostic diagnostic;
        std::unique_ptr<TCCState, decltype(&tcc_delete)> compiler(tcc_new(), tcc_delete);
        if (!compiler) {
            artifact->Reset();
            return NoSpace;
        }
        tcc_set_error_func(compiler.get(), &diagnostic, Diagnostic::Append);
        tcc_set_options(compiler.get(), "-std=c11 -nostdinc -nostdlib");
        tcc_define_symbol(compiler.get(), "__SWITCH__", "1");
        tcc_set_lib_path(compiler.get(), "romfs:/sdk/include");
        // TinyCC expands {B} after splitting path lists on colons.
        kumo_tcc_set_project_include(compiler.get(), this, LookupHeader);
        for (const char *path : {"{B}/tcc", "{B}/libnx", "{B}/libkumo", "{B}/newlib",
                                 "{B}/.project"})
            tcc_add_sysinclude_path(compiler.get(), path);
        const bool ok = tcc_set_output_type(compiler.get(), TCC_OUTPUT_OBJ) == 0 &&
                        tcc_compile_string(compiler.get(), text.get()) == 0 &&
                        tcc_output_file(compiler.get(), artifact->path) == 0;
        return Finish(*artifact, ok, out, &diagnostic);
    }

    Result Link(const LinkInput &in, StageOutput &out) {
        if (in.profile != KumoLibnx || in.count == 0 || in.count > MaxObjects)
            return Invalid;
        std::array<Artifact *, MaxObjects> inputs{};
        for (u32 i = 0; i < in.count; ++i) {
            inputs[i] = Find(in.objects[i]);
            if (!inputs[i])
                return Invalid;
            auto file = inputs[i]->Open("rb");
            u8 header[20]{};
            if (!file || std::fread(header, 1, sizeof(header), file.get()) != sizeof(header) ||
                std::memcmp(header, "\177ELF\2\1\1", 7) != 0 ||
                header[16] != 1 || header[17] != 0 || header[18] != 183 || header[19] != 0)
                return Invalid;
        }

        if (!ld_prepare_sdk())
            return IoError;
        Artifact *artifact = nullptr;
        KUMO_TRY(Create(0, artifact));
        Diagnostic diagnostic;
        char log_path[sizeof(artifact->path) + 4];
        std::snprintf(log_path, sizeof(log_path), "%s.log", artifact->path);
        File log(std::fopen(log_path, "w+b"), std::fclose);
        if (!log) {
            artifact->Reset();
            return IoError;
        }
        std::array<const char *, MaxObjects> paths{};
        for (u32 i = 0; i < in.count; ++i)
            paths[i] = inputs[i]->path;

        // The server dispatches serially. Capture GNU ld and BFD diagnostics
        // on this thread and restore the service's stream after every job.
        FILE *previous_stderr = stderr;
        stderr = log.get();
        const LdJobResult linked = ld_link_sdk(paths.data(), in.count, artifact->path);
        stderr = previous_stderr;
        if (std::fflush(log.get()) == 0 && std::fseek(log.get(), 0, SEEK_SET) == 0)
            diagnostic.size = std::fread(diagnostic.text, 1, sizeof(diagnostic.text), log.get());
        log.reset();
        std::remove(log_path);
        return Finish(*artifact, linked.status == 0, out, &diagnostic);
    }

    Result Convert(u32 id, StageOutput &out) {
        auto *input = Find(id);
        if (!input)
            return Invalid;
        Artifact *artifact = nullptr;
        KUMO_TRY(Create(0, artifact));
        auto source = input->Open("rb");
        auto destination = artifact->Open("wb");
        const bool ok = source && destination &&
                        elf2nso_convert(source.get(), destination.get(), MaxArtifact) == ELF2NSO_OK &&
                        std::fclose(destination.release()) == 0;
        destination.reset();
        return Finish(*artifact, ok, out);
    }

    Result Generate(u32 id, StageOutput &out) {
        auto *input = Find(id);
        if (!input || !input->size || input->size > DEVTOOLS_NPDM_MAX_JSON_SIZE)
            return Invalid;
        auto json = std::unique_ptr<char[]>(new (std::nothrow) char[input->size]);
        auto source = input->Open("rb");
        if (!json)
            return NoSpace;
        if (!source || std::fread(json.get(), 1, input->size, source.get()) != input->size)
            return IoError;
        Artifact *artifact = nullptr;
        KUMO_TRY(Create(0, artifact));
        void *data = nullptr;
        size_t size = 0;
        bool ok = devtools_build_npdm(json.get(), input->size, &data, &size);
        if (ok) {
            auto file = artifact->Open("wb");
            ok = file && std::fwrite(data, 1, size, file.get()) == size &&
                 std::fclose(file.release()) == 0;
            std::free(data);
        }
        return Finish(*artifact, ok, out);
    }

    Result Package(const PackageInput &in, StageOutput &out) {
        auto *nso = Find(in.nso);
        auto *npdm = Find(in.npdm);
        if (!nso || !npdm || nso == npdm)
            return Invalid;
        Artifact *program = nullptr, *meta = nullptr;
        KUMO_TRY(Create(0, program));
        Result rc = Create(0, meta);
        if (R_FAILED(rc)) {
            program->Reset();
            return rc;
        }
        auto code = nso->Open("rb"), descriptor = npdm->Open("rb");
        auto program_file = program->Open("w+b"), meta_file = meta->Open("w+b");
        bool ok = code && descriptor && program_file && meta_file &&
                  devtools_package_nca(code.get(), descriptor.get(), in.version,
                                       program_file.get(), meta_file.get()) == DEVTOOLS_NCA_OK;
        if (program_file && std::fclose(program_file.release()) != 0)
            ok = false;
        if (meta_file && std::fclose(meta_file.release()) != 0)
            ok = false;
        if (ok && Seal(*program) && Seal(*meta)) {
            out = {Completed, program->id, meta->id, 0};
        } else {
            program->Reset();
            meta->Reset();
            out.status = Failed;
        }
        return 0;
    }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};
        static constexpr CommandTable commands({
            MakeCommand<Devtools, NoData, Capabilities, 0, 0,
                [](Devtools &, const NoData &, Capabilities &out, auto &) -> Result {
                    out = {ProtocolVersion, KumoLibnx, MaxChunk, MaxArtifact, MaxSource, MaxObjects};
                    return 0;
                }>(GetCapabilities),
            MakeCommand<Devtools, CompileInput, StageOutput, 0, 0,
                [](Devtools &self, const CompileInput &in, StageOutput &out, auto &) {
                    return self.Compile(in, out);
                }>(CompileC),
            MakeCommand<Devtools, LinkInput, StageOutput, 0, 0,
                [](Devtools &self, const LinkInput &in, StageOutput &out, auto &) {
                    return self.Link(in, out);
                }>(LinkElf),
            MakeCommand<Devtools, u32, StageOutput, 0, 0,
                [](Devtools &self, u32 in, StageOutput &out, auto &) { return self.Convert(in, out); }>(ConvertNso),
            MakeCommand<Devtools, u32, StageOutput, 0, 0,
                [](Devtools &self, u32 in, StageOutput &out, auto &) { return self.Generate(in, out); }>(GenerateNpdm),
            MakeCommand<Devtools, PackageInput, StageOutput, 0, 0,
                [](Devtools &self, const PackageInput &in, StageOutput &out, auto &) {
                    return self.Package(in, out);
                }>(PackageNcas),
            MakeCommand<Devtools, u32, u32, 0, 0,
                [](Devtools &self, u32 size, u32 &id, auto &) -> Result {
                    if (size == 0)
                        return Invalid;
                    Artifact *artifact = nullptr;
                    KUMO_TRY(self.Create(size, artifact));
                    id = artifact->id;
                    return 0;
                }>(BeginUpload),
            MakeCommand<Devtools, ArtifactRange, NoData, 1, 0,
                [](Devtools &self, const ArtifactRange &in, NoData &, auto &args) {
                    return self.Write(in, args.In(0));
                }>(WriteArtifact, Mapped),
            MakeCommand<Devtools, ArtifactRange, NoData, 0, 1,
                [](Devtools &self, const ArtifactRange &in, NoData &, auto &args) {
                    return self.Read(in, args.Out(0));
                }>(ReadArtifact, Mapped),
            MakeCommand<Devtools, u32, NoData, 0, 0,
                [](Devtools &self, u32 id, NoData &, auto &) -> Result {
                    auto *artifact = self.Find(id, false);
                    if (!artifact)
                        return Invalid;
                    artifact->Reset();
                    return 0;
                }>(ReleaseArtifact),
            MakeCommand<Devtools, u32, u32, 0, 0,
                [](Devtools &self, u32 id, u32 &size, auto &) -> Result {
                    auto *artifact = self.Find(id);
                    if (!artifact)
                        return Invalid;
                    size = artifact->size;
                    return 0;
                }>(GetArtifactSize),
            MakeCommand<Devtools, HeaderInput, NoData, 0, 0,
                [](Devtools &self, const HeaderInput &in, NoData &, auto &) {
                    return self.RegisterProjectHeader(in);
                }>(RegisterHeader),
        });
        return kumo::ipc::Dispatch(this, commands, request, reply);
    }
};

Result Run() {
    KUMO_TRY(smInitialize());
    KUMO_TRY(fsInitialize());
    KUMO_TRY(fsdevMountSdmc());
    KUMO_TRY(romfsInit());
    static ObjectServer server({4, 4, 16});
    KUMO_TRY(server.Register({ServiceName, 4, nullptr, [](void *) { return MakeObject<Devtools>(); }}));
    return server.Run();
}
}

int main() {
    const Result result = Run();
    char message[80];
    const int size = std::snprintf(message, sizeof(message), "[devtools] stopped: 0x%08x\n", result);
    svcOutputDebugString(message, size);
    return 1;
}
