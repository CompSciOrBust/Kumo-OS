/* Native client for content storage, code and system save data on a scratch disk. */
#include <switch.h>
#include <kumo/assert.hpp>
#include <kumo/result.hpp>
#include <kumo/scope_exit.hpp>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
extern "C" {
#include <switch/services/fsldr.h>
}

namespace {
constexpr u64 Program = 0x0100000000001000, Damaged = 0x0100000000001001, Missing = 0x0100000000001fff;
constexpr u64 Save = 0x8000000000004242;
constexpr size_t MainSize = 300000;
constexpr FsSaveDataSpaceId Space = FsSaveDataSpaceId_System;
char buffer[MainSize + 16];
int checks = 0, failures = 0;
void Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char *fmt, ...) {
    char text[256]; va_list args; va_start(args, fmt);
    int n = std::vsnprintf(text, sizeof(text), fmt, args); va_end(args);
    if (n > 0) svcOutputDebugString(text, std::min<size_t>(n, sizeof(text) - 1));
}
void Check(const char *what, bool ok, Result rc = 0) {
    ++checks; if (!ok) ++failures;
    Log("[content_fs_test] %s: %s (rc=0x%x)\n", ok ? "PASS" : "FAIL", what, rc);
}
const char *Path(const char *path) {
    static char paths[2][FS_MAX_PATH]; static unsigned next = 0;
    char *out = paths[next++ % 2]; std::snprintf(out, FS_MAX_PATH, "%s", path); return out;
}
Result Read(FsFileSystem *fs, const char *path, size_t *size) {
    FsFile f; KUMO_TRY(fsFsOpenFile(fs, Path(path), FsOpenMode_Read, &f));
    kumo::ScopeExit close([&] { fsFileClose(&f); });
    s64 len = 0; KUMO_TRY(fsFileGetSize(&f, &len));
    if (len < 0 || static_cast<u64>(len) > sizeof(buffer)) return MAKERESULT(2, 6063);
    u64 read = 0; KUMO_TRY(fsFileRead(&f, 0, buffer, len, FsReadOption_None, &read));
    *size = read; return 0;
}
Result Write(FsFileSystem *fs, const char *path, const char *data, size_t size) {
    KUMO_TRY(fsFsCreateFile(fs, Path(path), size, 0));
    FsFile f; KUMO_TRY(fsFsOpenFile(fs, Path(path), FsOpenMode_Write, &f));
    kumo::ScopeExit close([&] { fsFileClose(&f); });
    return fsFileWrite(&f, 0, data, size, FsWriteOption_Flush);
}
Result OpenSave(FsFileSystem *out) { return fsOpen_SystemSaveData(out, Space, Save, {}); }
void TestStorage() {
    FsFileSystem fs{}; Result rc = fsOpenContentStorageFileSystem(&fs, FsContentStorageId_System);
    Check("open system content storage", R_SUCCEEDED(rc), rc);
    if (R_SUCCEEDED(rc)) {
        FsDir dir{}; rc = fsFsOpenDirectory(&fs, Path("/registered"), FsDirOpenMode_ReadFiles, &dir);
        s64 total = 0; if (R_SUCCEEDED(rc)) { FsDirectoryEntry entries[8]; rc = fsDirRead(&dir, &total, 8, entries); fsDirClose(&dir); }
        Check("list four installed NCAs", R_SUCCEEDED(rc) && total == 4, rc); fsFsClose(&fs);
    }
    rc = fsOpenContentStorageFileSystem(&fs, FsContentStorageId_User);
    Check("open user content storage", R_SUCCEEDED(rc), rc); if (R_SUCCEEDED(rc)) fsFsClose(&fs);
    rc = fsOpenContentStorageFileSystem(&fs, FsContentStorageId_System0);
    Check("System0 content storage is absent", R_FAILED(rc), rc); if (R_SUCCEEDED(rc)) fsFsClose(&fs);
}

void TestProgramIdByPath() {
    if (hosversionBefore(17, 0, 0)) return;

    FsFileSystem fs{};
    Result rc = fsOpenContentStorageFileSystem(&fs, FsContentStorageId_System);
    Check("open system content to look up NCA program IDs", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    kumo::ScopeExit close_fs([&] { fsFsClose(&fs); });

    FsDir dir{};
    rc = fsFsOpenDirectory(&fs, Path("/registered"), FsDirOpenMode_ReadFiles, &dir);
    Check("open registered NCA directory for program ID lookup", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    kumo::ScopeExit close_dir([&] { fsDirClose(&dir); });

    int program_files = 0, damaged_files = 0;
    for (;;) {
        FsDirectoryEntry entry{};
        s64 count = 0;
        rc = fsDirRead(&dir, &count, 1, &entry);
        if (R_FAILED(rc) || count == 0) break;

        char path[FS_MAX_PATH];
        const int length = std::snprintf(path, sizeof(path), "@SystemContent://registered/%s", entry.name);
        if (length < 0 || static_cast<size_t>(length) >= sizeof(path)) break;

        u64 id = 0;
        rc = fsGetProgramId(&id, path, FsContentAttributes_All);
        if (R_FAILED(rc)) break;
        program_files += id == Program;
        damaged_files += id == Damaged;
    }
    Check("read the header IDs from all installed Program and Meta NCAs",
          R_SUCCEEDED(rc) && program_files == 2 && damaged_files == 2, rc);

    u64 id = 0;
    rc = fsGetProgramId(&id, "@SystemContent:/registered/does-not-exist.nca", FsContentAttributes_None);
    Check("missing NCA path returns PathNotFound", kumo::IsResult(rc, MAKERESULT(2, 1)), rc);

    constexpr char InvalidArchive[] = "/program-id-invalid.nca";
    rc = Write(&fs, InvalidArchive, "not an NCA", 10);
    Check("create malformed archive for program ID lookup", R_SUCCEEDED(rc), rc);
    if (R_SUCCEEDED(rc)) {
        kumo::ScopeExit cleanup([&] { (void)fsFsDeleteFile(&fs, Path(InvalidArchive)); });
        rc = fsGetProgramId(&id, "@SystemContent:/program-id-invalid.nca", FsContentAttributes_None);
        Check("program ID lookup rejects a malformed NCA", kumo::IsResult(rc, MAKERESULT(2, 4528)), rc);
    }
}

void TestCode() {
    FsFileSystem code{}; FsCodeInfo info{};
    Result rc = fsldrOpenCodeFileSystem(&info, Program, NcmStorageId_BuiltInSystem, Path("/"), FsContentAttributes_None, &code);
    Check("open program code found by FS", R_SUCCEEDED(rc), rc);
    if (R_SUCCEEDED(rc)) {
        size_t size = 0; rc = Read(&code, "/main", &size);
        bool match = R_SUCCEEDED(rc) && size == MainSize;
        for (size_t i = 0; match && i < size; ++i) match = static_cast<u8>(buffer[i]) == static_cast<u8>(i * 7 + 3);
        Check("program main reads back intact", match, rc);
        rc = Read(&code, "/main.npdm", &size);
        Check("program NPDM reads back intact", R_SUCCEEDED(rc) && size == 9 && std::memcmp(buffer, "fake npdm", 9) == 0, rc);
        FsDir dir{}; rc = fsFsOpenDirectory(&code, Path("/"), FsDirOpenMode_ReadFiles | FsDirOpenMode_ReadDirs, &dir);
        s64 count = 0; if (R_SUCCEEDED(rc)) { FsDirectoryEntry entries[8]; rc = fsDirRead(&dir, &count, 8, entries); fsDirClose(&dir); }
        Check("code filesystem lists three files", R_SUCCEEDED(rc) && count == 3, rc);
        rc = fsFsCreateFile(&code, Path("/new"), 16, 0); Check("code filesystem is read-only", R_FAILED(rc), rc);
        fsFsClose(&code);
    }
    rc = fsldrOpenCodeFileSystem(&info, Missing, NcmStorageId_BuiltInSystem, Path("/"), FsContentAttributes_None, &code);
    Check("missing program is not found", R_FAILED(rc), rc); if (R_SUCCEEDED(rc)) fsFsClose(&code);
    rc = fsldrOpenCodeFileSystem(&info, Damaged, NcmStorageId_BuiltInSystem, Path("/"), FsContentAttributes_None, &code);
    if (R_SUCCEEDED(rc)) { size_t size = 0; rc = Read(&code, "/main", &size); fsFsClose(&code); }
    Check("damaged NCA fails hash verification", R_FAILED(rc), rc);
}
void CheckSystemSaveReader() {
    FsSaveDataInfoReader reader{};
    Result rc = fsOpenSaveDataInfoReader(&reader, Space);
    Check("open system save reader", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    kumo::ScopeExit close([&] { fsSaveDataInfoReaderClose(&reader); });

    bool found = false;
    for (;;) {
        FsSaveDataInfo info{};
        s64 count = 0;
        rc = fsSaveDataInfoReaderRead(&reader, &info, 1, &count);
        if (R_FAILED(rc) || count != 1) break;
        if (info.system_save_data_id == Save)
            found = info.save_data_id == Save && info.save_data_space_id == Space &&
                    info.save_data_type == FsSaveDataType_System;
    }
    Check("enumerate system save by its ID", R_SUCCEEDED(rc) && found, rc);
}

void TestSave() {
    constexpr char data[] = "saved"; FsFileSystem fs{}; Result rc = OpenSave(&fs);
    Check("missing save is not found", kumo::IsResult(rc, MAKERESULT(2, 1002)), rc);
    if (R_SUCCEEDED(rc)) fsFsClose(&fs);
    rc = fsCreate_SystemSaveData(Space, Save, 0x10000, 0x10000, 0); Check("create system save", R_SUCCEEDED(rc), rc);
    rc = fsCreate_SystemSaveData(Space, Save, 0x10000, 0x10000, 0); Check("duplicate save is refused", kumo::IsResult(rc, MAKERESULT(2, 2)), rc);
    CheckSystemSaveReader();
    rc = OpenSave(&fs); Check("open system save", R_SUCCEEDED(rc), rc); if (R_FAILED(rc)) return;
    FsFileSystem second{}; rc = OpenSave(&second); Check("second save mount is refused", R_FAILED(rc), rc); if (R_SUCCEEDED(rc)) fsFsClose(&second);
    rc = Write(&fs, "/lost.txt", data, sizeof(data)); Check("write without commit", R_SUCCEEDED(rc), rc); fsFsClose(&fs);
    rc = OpenSave(&fs); FsDirEntryType type{}; Result probe = R_SUCCEEDED(rc) ? fsFsGetEntryType(&fs, Path("/lost.txt"), &type) : rc;
    Check("uncommitted file is gone", R_SUCCEEDED(rc) && kumo::IsResult(probe, MAKERESULT(2, 1)), probe);
    rc = fsFsCreateDirectory(&fs, Path("/dir")); if (R_SUCCEEDED(rc)) rc = Write(&fs, "/dir/kept.txt", data, sizeof(data)); if (R_SUCCEEDED(rc)) rc = fsFsCommit(&fs);
    Check("write and commit", R_SUCCEEDED(rc), rc); fsFsClose(&fs);
    rc = OpenSave(&fs); size_t size = 0; if (R_SUCCEEDED(rc)) rc = Read(&fs, "/dir/kept.txt", &size);
    Check("committed file persists", R_SUCCEEDED(rc) && size == sizeof(data) && std::memcmp(buffer, data, size) == 0, rc);
    rc = fsDeleteSaveDataFileSystemBySaveDataSpaceId(Space, Save); Check("deleting mounted save is refused", R_FAILED(rc), rc); fsFsClose(&fs);
    rc = OpenSave(&fs); if (R_SUCCEEDED(rc)) { FsFile f{}; rc = fsFsOpenFile(&fs, Path("/dir/kept.txt"), FsOpenMode_Write, &f); if (R_SUCCEEDED(rc)) { rc = fsFsCommit(&fs); fsFileClose(&f); } fsFsClose(&fs); }
    Check("commit refuses an open writable file", kumo::IsResult(rc, MAKERESULT(2, 6457)), rc);
    rc = OpenSave(&fs);
    if (R_SUCCEEDED(rc)) {
        rc = Write(&fs, "/lost.txt", data, sizeof(data));
        fsFsClose(&fs);
    }
    Check("write uncommitted data before simulated interruption", R_SUCCEEDED(rc), rc);

    FsFileSystem system{};
    rc = fsOpenBisFileSystem(&system, FsBisPartitionId_System, Path(""));
    if (R_SUCCEEDED(rc)) {
        rc = fsFsRenameDirectory(&system, Path("/save/00_00_8000000000004242_00000000000000000000000000000000_00_0000/0"),
                                 Path("/save/00_00_8000000000004242_00000000000000000000000000000000_00_0000/old"));
        fsFsClose(&system);
    }
    Check("stage interrupted commit", R_SUCCEEDED(rc), rc);
    rc = OpenSave(&fs);
    if (R_SUCCEEDED(rc)) {
        rc = Read(&fs, "/dir/kept.txt", &size);
        Check("mount recovers last committed contents",
              R_SUCCEEDED(rc) && size == sizeof(data) && std::memcmp(buffer, data, size) == 0, rc);
        rc = fsFsGetEntryType(&fs, Path("/lost.txt"), &type);
        Check("recovery discards the uncommitted working tree", kumo::IsResult(rc, MAKERESULT(2, 1)), rc);
        fsFsClose(&fs);
    } else {
        Check("mount recovers last committed contents", false, rc);
    }
    FsSaveDataExtraData extra{}; rc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&extra, sizeof(extra), Space, Save);
    Check("read save flags", R_SUCCEEDED(rc) && extra.flags == 0, rc);
    extra.flags = FsSaveDataFlags_KeepAfterResettingSystemSaveData; rc = fsWriteSaveDataFileSystemExtraData(&extra, sizeof(extra), Space, Save);
    FsSaveDataExtraData again{}; Result rc2 = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&again, sizeof(again), Space, Save);
    Check("change and read save flags", R_SUCCEEDED(rc) && R_SUCCEEDED(rc2) && again.flags == extra.flags, rc);
    rc = fsDeleteSaveDataFileSystemBySaveDataSpaceId(Space, Save); Check("delete save", R_SUCCEEDED(rc), rc);
    rc = OpenSave(&fs); Check("deleted save is not found", kumo::IsResult(rc, MAKERESULT(2, 1002)), rc); if (R_SUCCEEDED(rc)) fsFsClose(&fs);
}

u64 TestApplicationSaveQueries(const FsSaveDataAttribute &attribute, FsSaveDataSpaceId space) {
    const struct {
        u8 space;
        u8 pad[7];
        FsSaveDataAttribute attribute;
    } lookup{static_cast<u8>(space), {}, attribute};
    FsSaveDataExtraData extra{};
    Result rc = serviceDispatchIn(fsGetServiceSession(), 69, lookup,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { &extra, sizeof(extra) } });
    Check("read application extra data by attribute",
          R_SUCCEEDED(rc) && extra.attr.application_id == Program && extra.owner_id == Program &&
          extra.data_size == 0x10000 && extra.journal_size == 0x10000, rc);

    FsSaveDataInfoReader reader{};
    rc = fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_All);
    Check("open all-space save reader", R_SUCCEEDED(rc), rc);
    u64 enumerated_id = 0;
    if (R_SUCCEEDED(rc)) {
        s64 count = 0;
        do {
            FsSaveDataInfo info{};
            rc = fsSaveDataInfoReaderRead(&reader, &info, 1, &count);
            if (R_SUCCEEDED(rc) && count == 1 && info.application_id == Program && info.save_data_space_id == space &&
                info.uid.uid[0] == attribute.uid.uid[0] && info.uid.uid[1] == attribute.uid.uid[1] &&
                info.save_data_type == FsSaveDataType_Account && info.size == 0x10000)
                enumerated_id = info.save_data_id;
        } while (R_SUCCEEDED(rc) && count == 1);
        Check("enumerate application save and reach end of reader", R_SUCCEEDED(rc) && count == 0 && enumerated_id != 0, rc);
        fsSaveDataInfoReaderClose(&reader);
    }

    FsSaveDataFilter filter{};
    filter.filter_by_application_id = true;
    filter.filter_by_user_id = true;
    filter.attr = attribute;
    rc = fsOpenSaveDataInfoReaderWithFilter(&reader, space, &filter);
    Check("open filtered save reader", R_SUCCEEDED(rc), rc);
    if (R_SUCCEEDED(rc)) {
        FsSaveDataInfo info[2]{};
        s64 count = 0;
        rc = fsSaveDataInfoReaderRead(&reader, info, 2, &count);
        Check("filtered reader returns one matching save with the same ID",
              R_SUCCEEDED(rc) && count == 1 && enumerated_id != 0 && info[0].save_data_id == enumerated_id, rc);
        fsSaveDataInfoReaderClose(&reader);
    }

    struct {
        u8 space;
        u8 pad[7];
        FsSaveDataFilter filter;
    } find{static_cast<u8>(space), {}, filter};
    FsSaveDataInfo info{};
    s64 count = 0;
    rc = serviceDispatchInOut(fsGetServiceSession(), 67, find, count,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { &info, sizeof(info) } });
    Check("find matching save in a bounded output buffer",
          R_SUCCEEDED(rc) && count == 1 && enumerated_id != 0 && info.save_data_id == enumerated_id, rc);
    ++find.filter.attr.uid.uid[0];
    rc = serviceDispatchInOut(fsGetServiceSession(), 67, find, count,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { &info, sizeof(info) } });
    Check("no match for a different user", R_SUCCEEDED(rc) && count == 0, rc);
    if (enumerated_id != 0) {
        FsSaveDataExtraData by_id{};
        rc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&by_id, sizeof(by_id), space, enumerated_id);
        Check("read application metadata by enumerated ID",
              R_SUCCEEDED(rc) && by_id.attr.application_id == Program, rc);
        by_id.flags = FsSaveDataFlags_KeepAfterResettingSystemSaveData;
        rc = fsWriteSaveDataFileSystemExtraData(&by_id, sizeof(by_id), space, enumerated_id);
        Check("write application flags by enumerated ID", R_SUCCEEDED(rc), rc);
        FsSaveDataExtraData updated{};
        rc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&updated, sizeof(updated), space, enumerated_id);
        Check("read application flags after update", R_SUCCEEDED(rc) && updated.flags == by_id.flags, rc);
    }
    return enumerated_id;
}

void TestSaveMetaFile(FsSaveDataSpaceId space, const FsSaveDataAttribute &attribute, const FsSaveDataMetaInfo &meta) {
    auto open = [&](FsFile *out, u32 type) -> Result {
        const struct {
            u8 space;
            u8 pad[3];
            u32 type;
            FsSaveDataAttribute attribute;
        } request{static_cast<u8>(space), {}, type, attribute};
        return serviceDispatchIn(fsGetServiceSession(), 80, request,
            .out_num_objects = 1, .out_objects = &out->s);
    };

    FsFile file{};
    Result rc = open(&file, FsSaveDataMetaType_ExtensionContext);
    Check("missing save meta type returns PathNotFound", kumo::IsResult(rc, MAKERESULT(2, 1)), rc);
    if (R_SUCCEEDED(rc)) fsFileClose(&file);
    rc = open(&file, FsSaveDataMetaType_None);
    Check("None is invalid for opening save meta", kumo::IsResult(rc, MAKERESULT(2, 6001)), rc);
    if (R_SUCCEEDED(rc)) fsFileClose(&file);

    rc = open(&file, meta.type);
    Check("open save thumbnail as IFile", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;

    s64 size = 0;
    rc = fsFileGetSize(&file, &size);
    Check("thumbnail has the requested size", R_SUCCEEDED(rc) && size == meta.size, rc);
    const s64 offset = meta.size - 4;
    char readback[4]{1, 1, 1, 1};
    u64 count = 0;
    rc = fsFileRead(&file, offset, readback, sizeof(readback), FsReadOption_None, &count);
    Check("thumbnail is initialized to zero",
          R_SUCCEEDED(rc) && count == sizeof(readback) && std::memcmp(readback, "\0\0\0\0", sizeof(readback)) == 0, rc);

    rc = fsDeleteSaveDataFileSystemBySaveDataAttribute(space, &attribute);
    Check("open thumbnail prevents save deletion", kumo::IsResult(rc, MAKERESULT(2, 7)), rc);

    constexpr char contents[] = "meta";
    rc = fsFileWrite(&file, offset, contents, sizeof(readback), FsWriteOption_Flush);
    Check("write to thumbnail", R_SUCCEEDED(rc), rc);
    fsFileClose(&file);

    rc = open(&file, meta.type);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileRead(&file, offset, readback, sizeof(readback), FsReadOption_None, &count);
        fsFileClose(&file);
    }
    Check("thumbnail contents persist across opens",
          R_SUCCEEDED(rc) && count == sizeof(readback) && std::memcmp(readback, contents, sizeof(readback)) == 0, rc);
}

void TestSaveCapacity(FsSaveDataSpaceId space, const FsSaveDataAttribute &attribute, u64 id, s64 committed_size) {
    constexpr s64 initial = 0x10000, extended = 0x20000;
    FsFileSystem fs{};
    Result rc = fsOpenSaveDataFileSystem(&fs, space, &attribute);
    Check("mount application save to check capacity", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    {
        kumo::ScopeExit close([&] { fsFsClose(&fs); });
        s64 total = 0, free = 0;
        rc = fsFsGetTotalSpace(&fs, Path("/"), &total);
        if (R_SUCCEEDED(rc)) rc = fsFsGetFreeSpace(&fs, Path("/"), &free);
        const s64 remaining = initial - committed_size;
        Check("save reports its own limit and remaining bytes",
              R_SUCCEEDED(rc) && total == initial && free == remaining, rc);

        rc = fsFsCreateFile(&fs, Path("/too-big"), remaining + 1, 0);
        Check("create refuses to exceed the total save limit", kumo::IsResult(rc, MAKERESULT(2, 30)), rc);

        rc = fsFsCreateDirectory(&fs, Path("/budget"));
        if (R_SUCCEEDED(rc)) rc = fsFsCreateFile(&fs, Path("/budget/file"), remaining - 4, 0);
        Check("allocate space within the save limit", R_SUCCEEDED(rc), rc);
        if (R_FAILED(rc)) return;

        FsFile file{};
        rc = fsFsOpenFile(&fs, Path("/budget/file"), FsOpenMode_Write | FsOpenMode_Append, &file);
        Check("open quota test file", R_SUCCEEDED(rc), rc);
        if (R_FAILED(rc)) return;
        rc = fsFileWrite(&file, remaining - 4, "abcde", 5, FsWriteOption_None);
        Check("append beyond save limit fails", kumo::IsResult(rc, MAKERESULT(2, 30)), rc);
        rc = fsFileWrite(&file, remaining - 4, "abcd", 4, FsWriteOption_None);
        if (R_SUCCEEDED(rc)) rc = fsFsGetFreeSpace(&fs, Path("/"), &free);
        Check("append to the limit consumes the last free bytes", R_SUCCEEDED(rc) && free == 0, rc);
        rc = fsFileSetSize(&file, remaining + 1);
        Check("SetSize beyond save limit fails", kumo::IsResult(rc, MAKERESULT(2, 30)), rc);
        rc = fsFileSetSize(&file, 8);
        if (R_SUCCEEDED(rc)) rc = fsFsGetFreeSpace(&fs, Path("/"), &free);
        Check("truncating a file returns capacity", R_SUCCEEDED(rc) && free == remaining - 8, rc);
        fsFileClose(&file);

        rc = fsFsDeleteDirectoryRecursively(&fs, Path("/budget"));
        if (R_SUCCEEDED(rc)) rc = fsFsGetFreeSpace(&fs, Path("/"), &free);
        Check("recursive delete returns the subtree's capacity", R_SUCCEEDED(rc) && free == remaining, rc);
        rc = fsExtendSaveDataFileSystem(space, id, extended, extended);
        Check("mounted save cannot be extended", kumo::IsResult(rc, MAKERESULT(2, 7)), rc);
    }

    rc = fsExtendSaveDataFileSystem(space, id, initial - 1, initial);
    Check("extend refuses to shrink an existing save", kumo::IsResult(rc, MAKERESULT(2, 6062)), rc);
    rc = fsExtendSaveDataFileSystem(space, id, extended, extended);
    Check("extend application save by its enumerated ID", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    rc = fsExtendSaveDataFileSystem(space, id, extended, extended);
    Check("repeating the same extension succeeds", R_SUCCEEDED(rc), rc);

    rc = fsOpenSaveDataFileSystem(&fs, space, &attribute);
    Check("remount the extended save", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    {
        kumo::ScopeExit close([&] { fsFsClose(&fs); });
        s64 total = 0;
        rc = fsFsGetTotalSpace(&fs, Path("/"), &total);
        if (R_SUCCEEDED(rc)) rc = fsFsCreateFile(&fs, Path("/grown"), initial + 1, 0);
        if (R_SUCCEEDED(rc)) rc = fsFsCommit(&fs);
        Check("extended save commits a file larger than the old limit",
              R_SUCCEEDED(rc) && total == extended, rc);
    }

    rc = fsOpenReadOnlySaveDataFileSystem(&fs, space, &attribute);
    Check("open the extended save read-only", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    kumo::ScopeExit close([&] { fsFsClose(&fs); });
    s64 free = 0;
    rc = fsFsGetFreeSpace(&fs, Path("/"), &free);
    Check("quota is recomputed from committed data on mount",
          R_SUCCEEDED(rc) && free == extended - initial - 1 - committed_size, rc);
}

void TestApplicationSave() {
    constexpr auto space = FsSaveDataSpaceId_User;
    constexpr AccountUid user{{1, 2}}, other_user{{2, 1}};
    constexpr FsSaveDataAttribute attribute{
        .application_id = Program, .uid = user, .save_data_type = FsSaveDataType_Account,
    };
    constexpr FsSaveDataCreationInfo creation{
        .save_data_size = 0x10000, .journal_size = 0x10000,
        .owner_id = Program, .save_data_space_id = space,
    };
    constexpr FsSaveDataMetaInfo meta{.size = 0x40060, .type = FsSaveDataMetaType_Thumbnail};
    constexpr char data[] = "application save";
    FsFileSystem fs{};
    Result rc = fsOpen_SaveData(&fs, Program, user);
    Check("missing application save", kumo::IsResult(rc, MAKERESULT(2, 1002)), rc);
    if (R_SUCCEEDED(rc)) fsFsClose(&fs);

    rc = fsCreateSaveDataFileSystem(&attribute, &creation, &meta);
    Check("create application save", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    kumo::ScopeExit cleanup([&] {
        (void)fsDeleteSaveDataFileSystemBySaveDataAttribute(space, &attribute);
    });

    const u64 id = TestApplicationSaveQueries(attribute, space);
    TestSaveMetaFile(space, attribute, meta);

    rc = fsCreateSaveDataFileSystem(&attribute, &creation, &meta);
    Check("duplicate application save", kumo::IsResult(rc, MAKERESULT(2, 2)), rc);
    rc = fsOpen_SaveData(&fs, Program, other_user);
    Check("save is scoped to its account", kumo::IsResult(rc, MAKERESULT(2, 1002)), rc);
    if (R_SUCCEEDED(rc)) fsFsClose(&fs);
    rc = fsOpen_SaveData(&fs, Program, user);
    Check("open application save", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;

    FsFileSystem second{};
    rc = fsOpen_SaveDataReadOnly(&second, Program, user);
    Check("read-only open respects exclusive mount", kumo::IsResult(rc, MAKERESULT(2, 7)), rc);
    if (R_SUCCEEDED(rc)) fsFsClose(&second);
    rc = Write(&fs, "/kept", data, sizeof(data));
    if (R_SUCCEEDED(rc)) rc = fsFsCommit(&fs);
    Check("commit application save", R_SUCCEEDED(rc), rc);
    rc = Write(&fs, "/discarded", data, sizeof(data));
    Check("write after commit", R_SUCCEEDED(rc), rc);
    fsFsClose(&fs);

    rc = fsOpen_SaveDataReadOnly(&fs, Program, user);
    Check("open application save read-only", R_SUCCEEDED(rc), rc);
    if (R_FAILED(rc)) return;
    size_t size = 0;
    rc = Read(&fs, "/kept", &size);
    Check("read-only mount reads committed contents",
          R_SUCCEEDED(rc) && size == sizeof(data) && std::memcmp(buffer, data, size) == 0, rc);
    FsDirEntryType type{};
    rc = fsFsGetEntryType(&fs, Path("/discarded"), &type);
    Check("read-only mount excludes uncommitted contents", kumo::IsResult(rc, MAKERESULT(2, 1)), rc);
    rc = fsFsDeleteFile(&fs, Path("/kept"));
    Check("read-only mount refuses deletion", kumo::IsResult(rc, MAKERESULT(2, 6369)), rc);
    rc = fsFsCreateDirectory(&fs, Path("/new"));
    Check("read-only mount refuses creation", kumo::IsResult(rc, MAKERESULT(2, 6369)), rc);
    FsFile file{};
    rc = fsFsOpenFile(&fs, Path("/kept"), FsOpenMode_Write, &file);
    Check("read-only mount refuses writable handles", kumo::IsResult(rc, MAKERESULT(2, 6072)), rc);
    if (R_SUCCEEDED(rc)) fsFileClose(&file);
    rc = fsFsCommit(&fs);
    Check("read-only commit succeeds", R_SUCCEEDED(rc), rc);
    fsFsClose(&fs);
    TestSaveCapacity(space, attribute, id, sizeof(data));

    rc = fsDeleteSaveDataFileSystemBySaveDataSpaceId(space, id);
    Check("delete application save by enumerated ID", id != 0 && R_SUCCEEDED(rc), rc);
    rc = fsOpen_SaveData(&fs, Program, user);
    Check("application save is absent after deletion by ID", kumo::IsResult(rc, MAKERESULT(2, 1002)), rc);
    if (R_SUCCEEDED(rc)) fsFsClose(&fs);
}
}
extern "C" {
u32 __nx_applet_type = AppletType_None;
void __libnx_initheap() { alignas(16) static char heap[1024 * 1024]; extern char *fake_heap_start, *fake_heap_end; fake_heap_start = heap; fake_heap_end = heap + sizeof(heap); }
void __appInit() { SecmonArgs config{{0xC3000002, 65011}}; svcCallSecureMonitor(&config); KUMO_ASSERT(config.X[0] == 0 && config.X[1] != 0); hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8)); KUMO_ABORT_RESULT(smInitialize()); }
void __appExit() { smExit(); }
void __libnx_exit(int) { for (;;) svcSleepThread(1000000000); }
}
int main(int, char **) {
    Log("[content_fs_test] starting\n");
    Result rc = fsInitialize(); Check("initialize FS", R_SUCCEEDED(rc), rc);
    if (R_SUCCEEDED(rc)) { TestStorage(); TestProgramIdByPath(); rc = fsldrInitialize(); Check("initialize loader FS", R_SUCCEEDED(rc), rc); if (R_SUCCEEDED(rc)) { TestCode(); fsldrExit(); } TestSave(); TestApplicationSave(); }
    Log("[content_fs_test] done: %d checks, %d failure(s)\n", checks, failures);
    for (;;) svcSleepThread(60000000000LL);
}
