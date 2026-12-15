/* A program installed as NCAs and started by pm and the loader. */
#include <switch.h>
#include <kumo/assert.hpp>
#include <kumo/log.h>
#include <kumo/result.hpp>
#include <kumo/scope_exit.hpp>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace {
    void Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    void Log(const char *fmt, ...) {
        char buf[0x100];
        std::va_list args;
        va_start(args, fmt);
        const int len = std::vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        if (len > 0) logWrite(buf, std::min<size_t>(len, sizeof(buf) - 1));
    }

    char g_path[FS_MAX_PATH] = "/hello_program.txt";

    Result ReadProgramRomFs(u64 program_id) {
        constexpr char Text[] = "hello from RomFS";
        KUMO_TRY(fsInitialize());
        kumo::ScopeExit close_fs([] { fsExit(); });

        auto read_message = [&](FsFileSystem &romfs) -> Result {
            kumo::ScopeExit close_romfs([&] { fsFsClose(&romfs); });
            char path[FS_MAX_PATH] = "/message.txt";
            FsFile file{};
            KUMO_TRY(fsFsOpenFile(&romfs, path, FsOpenMode_Read, &file));
            kumo::ScopeExit close_file([&] { fsFileClose(&file); });
            char bytes[sizeof(Text)]{};
            u64 read = 0;
            KUMO_TRY(fsFileRead(&file, 0, bytes, sizeof(bytes), FsReadOption_None, &read));
            KUMO_UNLESS(read == sizeof(Text) - 1 && std::memcmp(bytes, Text, read) == 0, MAKERESULT(2, 4000));
            return 0;
        };

        FsFileSystem romfs{};
        KUMO_TRY(fsOpenDataFileSystemByCurrentProcess(&romfs));
        KUMO_TRY(read_message(romfs));
        KUMO_TRY(fsOpenDataFileSystemByProgramId(&romfs, program_id));
        KUMO_TRY(read_message(romfs));
        const Result missing = fsOpenDataFileSystemByProgramId(&romfs, UINT64_MAX);
        if (R_SUCCEEDED(missing))
            fsFsClose(&romfs);
        KUMO_UNLESS(kumo::IsResult(missing, MAKERESULT(2, 1002)), MAKERESULT(2, 4000));

        constexpr char passed[] = "[hello_program] RomFS filesystem by program ID: PASS\n";
        svcOutputDebugString(passed, sizeof(passed) - 1);

        KUMO_TRY(romfsMountDataStorageFromProgram(program_id, "fixture_rom"));
        kumo::ScopeExit unmount([] { romfsUnmount("fixture_rom"); });
        FILE *stream = std::fopen("fixture_rom:/message.txt", "rb");
        KUMO_UNLESS(stream != nullptr, MAKERESULT(2, 4000));
        kumo::ScopeExit close_stream([&] { std::fclose(stream); });
        char bytes[sizeof(Text)]{};
        const size_t size = std::fread(bytes, 1, sizeof(bytes), stream);
        KUMO_UNLESS(size == sizeof(Text) - 1 && std::memcmp(bytes, Text, size) == 0, MAKERESULT(2, 4000));
        return 0;
    }

    Result ReadSystemDataRomFs() {
        constexpr u64 DataId = 0x0100000000001ff0;
        constexpr char Text[] = "hello from SystemData";
        KUMO_TRY(fsInitialize());
        kumo::ScopeExit close_fs([] { fsExit(); });
        KUMO_TRY(romfsMountFromDataArchive(DataId, NcmStorageId_BuiltInSystem, "fixture_data"));
        kumo::ScopeExit unmount([] { romfsUnmount("fixture_data"); });
        FILE *stream = std::fopen("fixture_data:/message.txt", "rb");
        KUMO_UNLESS(stream != nullptr, MAKERESULT(2, 4000));
        kumo::ScopeExit close_stream([&] { std::fclose(stream); });
        char bytes[sizeof(Text)]{};
        const size_t size = std::fread(bytes, 1, sizeof(bytes), stream);
        KUMO_UNLESS(size == sizeof(Text) - 1 && std::memcmp(bytes, Text, size) == 0, MAKERESULT(2, 4000));
        return 0;
    }

    Result UseSdCard() {
        constexpr char Text[] = "written by a program the loader started\n";
        KUMO_TRY(fsInitialize());
        kumo::ScopeExit close_fs([] { fsExit(); });
        FsFileSystem sd;
        KUMO_TRY(fsOpenSdCardFileSystem(&sd));
        kumo::ScopeExit close_sd([&] { fsFsClose(&sd); });
        const Result deleted = fsFsDeleteFile(&sd, g_path);
        if (R_FAILED(deleted) && !kumo::IsResult(deleted, MAKERESULT(2, 1))) return deleted;
        KUMO_TRY(fsFsCreateFile(&sd, g_path, sizeof(Text) - 1, 0));
        FsFile file;
        KUMO_TRY(fsFsOpenFile(&sd, g_path, FsOpenMode_Read | FsOpenMode_Write, &file));
        kumo::ScopeExit close_file([&] { fsFileClose(&file); });
        KUMO_TRY(fsFileWrite(&file, 0, Text, sizeof(Text) - 1, FsWriteOption_Flush));
        char read_back[sizeof(Text)] = {};
        u64 read = 0;
        KUMO_TRY(fsFileRead(&file, 0, read_back, sizeof(Text) - 1, FsReadOption_None, &read));
        KUMO_UNLESS(read == sizeof(Text) - 1 && std::memcmp(read_back, Text, read) == 0,
                    MAKERESULT(2, 4000));
        return 0;
    }
}

extern "C" {
    u32 __nx_applet_type = AppletType_None;
    void __libnx_initheap() {
        alignas(16) static char heap[1024 * 1024];
        extern char *fake_heap_start, *fake_heap_end;
        fake_heap_start = heap;
        fake_heap_end = heap + sizeof(heap);
    }
    void __appInit() {
        SecmonArgs config{{0xC3000002, 65011}};
        svcCallSecureMonitor(&config);
        KUMO_ASSERT(config.X[0] == 0 && config.X[1] != 0);
        hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
        KUMO_ABORT_RESULT(smInitialize());
    }
    void __appExit() { smExit(); }
    void __libnx_exit(int) { svcExitProcess(); }
}

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "--pm-test-crash") == 0)
        svcBreak(BreakReason_Panic, 0, 0);

    constexpr char before_init[] = "hello_program: logging before logInit\n";
    logWrite(before_init, sizeof(before_init) - 1);
    const bool lm_available = logInit();
    if (lm_available) KUMO_ABORT_RESULT(logReaderStart());
    u64 program_id = 0, process_id = 0;
    KUMO_ABORT_RESULT(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0));
    KUMO_ABORT_RESULT(svcGetProcessId(&process_id, CUR_PROCESS_HANDLE));
    Log("[hello_program] running: program %016lx, process %lu\n", program_id, process_id);
    const Result romfs = ReadProgramRomFs(program_id);
    if (R_SUCCEEDED(romfs)) {
        constexpr char passed[] = "[hello_program] RomFS filesystem and program storage: PASS\n";
        svcOutputDebugString(passed, sizeof(passed) - 1);
    } else if (!kumo::IsResult(romfs, MAKERESULT(2, 1002))) {
        char failure[96];
        const int size = std::snprintf(failure, sizeof(failure),
                                       "[hello_program] RomFS filesystem and program storage: FAIL (rc=0x%x)\n", romfs);
        if (size > 0) svcOutputDebugString(failure, std::min<size_t>(size, sizeof(failure) - 1));
    }
    if (R_SUCCEEDED(ReadSystemDataRomFs())) {
        constexpr char passed[] = "[hello_program] SystemData RomFS: PASS\n";
        svcOutputDebugString(passed, sizeof(passed) - 1);
    }
    const Result rc = UseSdCard();
    Log("[hello_program] wrote and read back a file on the SD card: %s (rc=0x%x)\n",
        R_SUCCEEDED(rc) ? "PASS" : "FAIL", rc);
    if (lm_available) {
        char captured[512];
        size_t size = 0;
        u32 drops = 0;
        KUMO_ABORT_RESULT(logReaderGet(captured, sizeof(captured) - 1, &size, &drops));
        captured[size] = '\0';
        KUMO_ASSERT(drops == 0 && std::strstr(captured, "[hello_program] running:") &&
                    std::strstr(captured, "wrote and read back a file"));
        KUMO_ABORT_RESULT(logReaderGet(captured, sizeof(captured), &size, &drops));
        KUMO_ASSERT(size == 0 && drops == 0);
        KUMO_ABORT_RESULT(logReaderStop());
        constexpr char passed[] = "hello_program: LM reader PASS\n";
        svcOutputDebugString(passed, sizeof(passed) - 1);
    }
    return R_SUCCEEDED(rc) ? 0 : 1;
}
