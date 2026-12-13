#include "fs_filesystem.hpp"
#include "fs_save_data.hpp"
#include "fs_save_filesystem.hpp"
#include "../fat/fs_fat_volumes.hpp"
#include "../partition/fs_partitions.hpp"
#include <algorithm>
#include <tuple>

namespace kumo::horizon::hzfs::savedata {

    namespace {

        constexpr const char SaveDirectory[] = "/save";
        constexpr const char ExtraDataName[] = "extra";
        constexpr const char LockFileName[]  = ".lock";
        constexpr const char ThumbnailName[] = "meta1";
        constexpr const char ExtensionContextName[] = "meta2";

        const char *GetMetaFileName(u32 type) {
            switch (type) {
                case 1: return ThumbnailName;
                case 2: return ExtensionContextName;
                default: return nullptr;
            }
        }

        constexpr size_t SavePathLengthMax = 96;

        /* Serializes creation, deletion and extra data access. Mounted save data have their own locking. */
        constinit kumo::Mutex g_mutex;

        Result GetVolume(fat::Volume *out, fs::SaveDataSpaceId space_id) {
            switch (space_id) {
                case fs::SaveDataSpaceId::System:
                case fs::SaveDataSpaceId::ProperSystem:
                    *out = fat::Volume_System;
                    break;
                case fs::SaveDataSpaceId::User:
                    *out = fat::Volume_User;
                    break;
                case fs::SaveDataSpaceId::SafeMode:
                    *out = fat::Volume_Safe;
                    break;
                case fs::SaveDataSpaceId::SdSystem:
                case fs::SaveDataSpaceId::SdUser:
                    KUMO_UNLESS(partition::FindPartition(partition::SdCardPartitionName) != nullptr, fs::ResultSdCardNotPresent());
                    *out = fat::Volume_SdCard;
                    break;
                default:
                    KUMO_THROW(fs::ResultInvalidSaveDataSpaceId());
            }
            KUMO_SUCCEED();
        }

        Result CheckAttribute(const fs::SaveDataAttribute &attribute) {
            KUMO_UNLESS(attribute.type == fs::SaveDataType::System, fs::ResultInvalidArgument());
            KUMO_UNLESS(attribute.system_save_data_id != fs::InvalidSystemSaveDataId, fs::ResultInvalidArgument());
            KUMO_SUCCEED();
        }

        Result CheckApplicationAttribute(const fs::SaveDataAttribute &attribute) {
            switch (attribute.type) {
                case fs::SaveDataType::Account:
                case fs::SaveDataType::Bcat:
                case fs::SaveDataType::Device:
                case fs::SaveDataType::Cache:
                    break;
                default:
                    return fs::ResultInvalidArgument();
            }
            KUMO_UNLESS(attribute.program_id.value != 0 && attribute.system_save_data_id == 0,
                        fs::ResultInvalidArgument());
            KUMO_UNLESS(attribute.rank == fs::SaveDataRank::Primary || attribute.rank == fs::SaveDataRank::Secondary,
                        fs::ResultInvalidArgument());
            KUMO_SUCCEED();
        }

        void MakeSavePath(char *dst, size_t dst_size, fs::SaveDataSpaceId space,
                          const fs::SaveDataAttribute &attribute, const char *leaf = nullptr) {
            const bool system = attribute.type == fs::SaveDataType::System;
            const u64 owner_key = system ? attribute.system_save_data_id : attribute.program_id.value;
            int len = std::snprintf(dst, dst_size, "%s/%02x_%02x_%016" PRIx64 "_%016" PRIx64 "%016" PRIx64 "_%02x_%04x",
                                    SaveDirectory, static_cast<unsigned>(space), static_cast<unsigned>(attribute.type),
                                    owner_key, attribute.user_id.data[1], attribute.user_id.data[0],
                                    static_cast<unsigned>(attribute.rank), static_cast<unsigned>(attribute.index));
            KUMO_ASSERT(len > 0 && static_cast<size_t>(len) < dst_size);
            if (leaf != nullptr) {
                len += std::snprintf(dst + len, dst_size - len, "/%s", leaf);
                KUMO_ASSERT(static_cast<size_t>(len) < dst_size);
            }
        }

        Result MakePath(fs::Path *out, const char *path) {
            KUMO_RETURN(out->InitializeWithNormalization(path));
        }

        /* A save data exists once its extra data has been written, which is the last step of creating it. */
        Result ReadExtraDataFile(fs::SaveDataExtraData *out, fs::fsa::IFileSystem *volume_fs, const char *path) {
            fs::Path fs_path;
            KUMO_TRY(MakePath(std::addressof(fs_path), path));

            std::unique_ptr<fs::fsa::IFile> file;
            { const Result rc = volume_fs->OpenFile(std::addressof(file), fs_path, fs::OpenMode_Read); KUMO_TRY(rc == fs::ResultPathNotFound() ? fs::ResultTargetNotFound() : rc); }

            size_t read;
            KUMO_TRY(file->Read(std::addressof(read), 0, out, sizeof(*out), fs::ReadOption()));
            KUMO_UNLESS(read == sizeof(*out), fs::ResultTargetNotFound());
            KUMO_SUCCEED();
        }

        Result ReadExtraDataImpl(fs::SaveDataExtraData *out, fs::fsa::IFileSystem *volume_fs,
                                 fs::SaveDataSpaceId space, const fs::SaveDataAttribute &attribute) {
            char path[SavePathLengthMax];
            MakeSavePath(path, sizeof(path), space, attribute, ExtraDataName);
            return ReadExtraDataFile(out, volume_fs, path);
        }

        bool MatchesFilter(const fs::SaveDataAttribute &attribute, const fs::SaveDataFilter &filter) {
            const auto &key = filter.attribute;
            return attribute.rank == filter.rank &&
                   (!filter.by_program_id || attribute.program_id.value == key.program_id.value) &&
                   (!filter.by_type || attribute.type == key.type) &&
                   (!filter.by_user || attribute.user_id == key.user_id) &&
                   (!filter.by_system_id || attribute.system_save_data_id == key.system_save_data_id) &&
                   (!filter.by_index || attribute.index == key.index);
        }

        u64 ApplicationSaveId(std::string_view path) {
            /* FNV-1a over the canonical storage key, with the system-save bit clear. */
            u64 hash = 14695981039346656037ull;
            for (unsigned char byte : path)
                hash = (hash ^ byte) * 1099511628211ull;
            return std::max<u64>(1, hash & (UINT64_MAX >> 1));
        }

        Result ListSpace(std::vector<fs::SaveDataInfo> &out, fs::SaveDataSpaceId space,
                         const fs::SaveDataFilter *filter, bool all_spaces) {
            fat::Volume volume;
            const Result volume_result = GetVolume(&volume, space);
            if (all_spaces && volume_result == fs::ResultSdCardNotPresent())
                return 0;
            KUMO_TRY(volume_result);

            std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
            const Result open = fat::OpenVolume(&volume_fs, volume);
            const bool optional_sd = volume == fat::Volume_SdCard && open == fs::ResultFatFileSystemCorrupted();
            if (all_spaces && (open == fs::ResultPartitionNotFound() || optional_sd))
                return 0;
            KUMO_TRY(open);

            fs::Path root;
            KUMO_TRY(MakePath(&root, SaveDirectory));
            std::unique_ptr<fs::fsa::IDirectory> directory;
            const Result opened = volume_fs->OpenDirectory(&directory, root,
                                                            fs::OpenDirectoryMode_Directory | fs::OpenDirectoryMode_NotRequireFileSize);
            if (opened == fs::ResultPathNotFound())
                return 0;
            KUMO_TRY(opened);

            fs::DirectoryEntry entry;
            fs::SaveDataExtraData extra;
            for (;;) {
                s64 count;
                KUMO_TRY(directory->Read(&count, &entry, 1));
                if (count == 0)
                    return 0;

                char path[SavePathLengthMax];
                const int length = std::snprintf(path, sizeof(path), "%s/%s/%s",
                                                 SaveDirectory, entry.name, ExtraDataName);
                if (length < 0 || static_cast<size_t>(length) >= sizeof(path))
                    continue;

                const Result read = ReadExtraDataFile(&extra, volume_fs.get(), path);
                if (read == fs::ResultTargetNotFound())
                    continue;
                KUMO_TRY(read);

                const auto &attribute = extra.attr;
                const bool system = attribute.type == fs::SaveDataType::System;
                const Result valid = system ? CheckAttribute(attribute) : CheckApplicationAttribute(attribute);
                if (R_FAILED(valid) || (filter && !MatchesFilter(attribute, *filter)))
                    continue;

                char expected[SavePathLengthMax];
                MakeSavePath(expected, sizeof(expected), space, attribute, ExtraDataName);
                if (strcasecmp(path, expected) != 0)
                    continue;

                out.push_back({
                    .id = system ? attribute.system_save_data_id : ApplicationSaveId(expected),
                    .space = space,
                    .type = attribute.type,
                    .user_id = attribute.user_id,
                    .system_save_data_id = attribute.system_save_data_id,
                    .program_id = attribute.program_id,
                    .size = extra.available_size,
                    .index = attribute.index,
                    .rank = attribute.rank,
                });
            }
        }

        Result WriteExtraDataImpl(fs::fsa::IFileSystem *volume_fs, fs::SaveDataSpaceId space, const fs::SaveDataAttribute &attribute, const fs::SaveDataExtraData &extra_data,
                                  const char *name = ExtraDataName) {
            char path[SavePathLengthMax];
            MakeSavePath(path, sizeof(path), space, attribute, name);

            fs::Path fs_path;
            KUMO_TRY(MakePath(std::addressof(fs_path), path));

            { const Result rc = volume_fs->CreateFile(fs_path, sizeof(extra_data), 0); if (rc != fs::ResultPathAlreadyExists()) { KUMO_TRY(rc); } }

            std::unique_ptr<fs::fsa::IFile> file;
            KUMO_TRY(volume_fs->OpenFile(std::addressof(file), fs_path, fs::OpenMode_Write));
            KUMO_RETURN(file->Write(0, std::addressof(extra_data), sizeof(extra_data), fs::WriteOption::Flush));
        }

        Result DeleteDirectoryIfExists(fs::fsa::IFileSystem *volume_fs, const char *path) {
            fs::Path fs_path;
            KUMO_TRY(MakePath(std::addressof(fs_path), path));

            { const Result rc = volume_fs->DeleteDirectoryRecursively(fs_path); if (rc != fs::ResultPathNotFound()) { KUMO_TRY(rc); } }
            KUMO_SUCCEED();
        }

        Result CreateDirectoryIfMissing(fs::fsa::IFileSystem *volume_fs, const char *path) {
            fs::Path fs_path;
            KUMO_TRY(MakePath(std::addressof(fs_path), path));

            { const Result rc = volume_fs->CreateDirectory(fs_path); if (rc != fs::ResultPathAlreadyExists()) { KUMO_TRY(rc); } }
            KUMO_SUCCEED();
        }

    }

    static Result CreateSaveData(const fs::SaveDataAttribute &attribute, const fs::SaveDataCreationInfo &creation_info,
                                 const fs::SaveDataMetaInfo &meta) {
        KUMO_UNLESS(creation_info.size >= 0 && creation_info.journal_size >= 0 &&
                    creation_info.size <= INT64_MAX - creation_info.journal_size, fs::ResultInvalidSize());
        const auto space = creation_info.space_id;

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);

        auto extra_data = fs::AllocateShared<fs::SaveDataExtraData>();
        KUMO_UNLESS(extra_data != nullptr, fs::ResultAllocationMemoryFailedInFileSystemProxyImplA());
        const Result read = ReadExtraDataImpl(extra_data.get(), volume_fs.get(), space, attribute);
        KUMO_UNLESS(R_FAILED(read), fs::ResultPathAlreadyExists());
        if (read != fs::ResultTargetNotFound()) return read;

        /* Anything at the path now is the remains of a creation that did not finish. */
        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space, attribute);
        KUMO_TRY(DeleteDirectoryIfExists(volume_fs.get(), path));

        KUMO_TRY(CreateDirectoryIfMissing(volume_fs.get(), SaveDirectory));
        KUMO_TRY(CreateDirectoryIfMissing(volume_fs.get(), path));

        if (meta.type != 0) {
            MakeSavePath(path, sizeof(path), space, attribute, GetMetaFileName(meta.type));
            fs::Path meta_path;
            KUMO_TRY(MakePath(std::addressof(meta_path), path));
            KUMO_TRY(volume_fs->CreateFile(meta_path, meta.size, 0));
            std::unique_ptr<fs::fsa::IFile> file;
            KUMO_TRY(volume_fs->OpenFile(&file, meta_path, fs::OpenMode_Write));
            /* FatFs can allocate clusters without clearing their previous contents. */
            static constexpr std::byte zeros[4096] = {};
            for (u64 offset = 0; offset < meta.size;) {
                const size_t size = std::min<u64>(sizeof(zeros), meta.size - offset);
                KUMO_TRY(file->Write(offset, zeros, size, fs::WriteOption::None));
                offset += size;
            }
            KUMO_TRY(file->Flush());
        }

        *extra_data = {};
        extra_data->attr           = attribute;
        extra_data->owner_id       = creation_info.owner_id;
        extra_data->flags          = creation_info.flags;
        extra_data->available_size = creation_info.size;
        extra_data->journal_size   = creation_info.journal_size;
        constexpr const char PendingExtraDataName[] = "extra.tmp";
        KUMO_TRY(WriteExtraDataImpl(volume_fs.get(), space, attribute, *extra_data, PendingExtraDataName));

        fs::Path pending, published;
        MakeSavePath(path, sizeof(path), space, attribute, PendingExtraDataName);
        KUMO_TRY(MakePath(&pending, path));
        MakeSavePath(path, sizeof(path), space, attribute, ExtraDataName);
        KUMO_TRY(MakePath(&published, path));
        return volume_fs->RenameFile(pending, published);
    }

    Result CreateSystemSaveData(const fs::SaveDataAttribute &attribute, const fs::SaveDataCreationInfo &creation_info) {
        KUMO_TRY(CheckAttribute(attribute));
        return CreateSaveData(attribute, creation_info, {});
    }

    Result CreateApplicationSaveData(const fs::SaveDataAttribute &attribute, const fs::SaveDataCreationInfo &creation_info,
                                     const fs::SaveDataMetaInfo &meta) {
        KUMO_TRY(CheckApplicationAttribute(attribute));
        KUMO_UNLESS(meta.type <= 2 && (meta.type != 0 || meta.size == 0), fs::ResultInvalidArgument());
        return CreateSaveData(attribute, creation_info, meta);
    }

    static Result OpenSaveData(std::shared_ptr<fs::fsa::IFileSystem> *out, fs::SaveDataSpaceId space_id,
                               const fs::SaveDataAttribute &attribute, bool read_only) {
        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);

        fs::SaveDataExtraData extra_data{};
        KUMO_TRY(ReadExtraDataImpl(&extra_data, volume_fs.get(), space_id, attribute));

        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space_id, attribute);

        fs::Path fs_path;
        KUMO_TRY(MakePath(std::addressof(fs_path), path));

        auto directory_fs = fs::AllocateShared<fs::fsa::SubDirectoryFileSystem>(std::move(volume_fs));
        KUMO_UNLESS(directory_fs != nullptr, fs::ResultAllocationMemoryFailedInFileSystemProxyImplA());
        KUMO_TRY(directory_fs->Initialize(fs_path));

        return MountJournal(out, std::move(directory_fs), extra_data.available_size, read_only);
    }

    Result OpenSystemSaveData(std::shared_ptr<fs::fsa::IFileSystem> *out, fs::SaveDataSpaceId space_id,
                              const fs::SaveDataAttribute &attribute) {
        KUMO_TRY(CheckAttribute(attribute));
        return OpenSaveData(out, space_id, attribute, false);
    }

    Result OpenApplicationSaveData(std::shared_ptr<fs::fsa::IFileSystem> *out, fs::SaveDataSpaceId space_id,
                                   const fs::SaveDataAttribute &attribute, bool read_only) {
        KUMO_TRY(CheckApplicationAttribute(attribute));
        return OpenSaveData(out, space_id, attribute, read_only);
    }

    Result OpenSaveDataMetaFile(std::unique_ptr<fs::fsa::IFile> *out,
                                std::shared_ptr<fs::fsa::IFileSystem> *out_owner, fs::SaveDataSpaceId space,
                                const fs::SaveDataAttribute &attribute, u32 type) {
        const char *name = GetMetaFileName(type);
        KUMO_UNLESS(name != nullptr, fs::ResultInvalidArgument());
        KUMO_TRY(attribute.type == fs::SaveDataType::System ? CheckAttribute(attribute) : CheckApplicationAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(&volume, space));
        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(&volume_fs, volume));

        std::scoped_lock lock(g_mutex);
        fs::SaveDataExtraData extra;
        KUMO_TRY(ReadExtraDataImpl(&extra, volume_fs.get(), space, attribute));

        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space, attribute, name);
        fs::Path fs_path;
        KUMO_TRY(MakePath(&fs_path, path));
        KUMO_TRY(volume_fs->OpenFile(out, fs_path, fs::OpenMode_ReadWrite));
        *out_owner = std::move(volume_fs);
        return 0;
    }

    static Result CheckSaveFileUnlocked(fs::fsa::IFileSystem &volume, fs::SaveDataSpaceId space,
                                        const fs::SaveDataAttribute &attribute, const char *name) {
        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space, attribute, name);
        fs::Path fs_path;
        KUMO_TRY(MakePath(&fs_path, path));
        std::unique_ptr<fs::fsa::IFile> file;
        const Result result = volume.OpenFile(&file, fs_path, fs::OpenMode_ReadWrite);
        return result == fs::ResultPathNotFound() ? 0 : result;
    }

    static Result DeleteSaveDataImpl(fs::fsa::IFileSystem *volume_fs, fs::SaveDataSpaceId space_id,
                                     const fs::SaveDataAttribute &attribute) {
        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space_id, attribute);

        fs::Path fs_path;
        KUMO_TRY(MakePath(std::addressof(fs_path), path));

        /* Check for open handles before recursive deletion can remove any files. */
        for (const char *name : {LockFileName, ThumbnailName, ExtensionContextName})
            KUMO_TRY(CheckSaveFileUnlocked(*volume_fs, space_id, attribute, name));

        { const Result rc = volume_fs->DeleteDirectoryRecursively(fs_path); KUMO_TRY(rc == fs::ResultPathNotFound() ? fs::ResultTargetNotFound() : rc); }
        KUMO_SUCCEED();
    }
    Result DeleteSaveData(fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute) {
        KUMO_TRY(attribute.type == fs::SaveDataType::System ? CheckAttribute(attribute) : CheckApplicationAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);

        return DeleteSaveDataImpl(volume_fs.get(), space_id, attribute);
    }

    Result ListSaveData(std::vector<fs::SaveDataInfo> &out, std::optional<fs::SaveDataSpaceId> space,
                        const fs::SaveDataFilter *filter) {
        std::scoped_lock lock(g_mutex);
        try {
            if (space) {
                KUMO_TRY(ListSpace(out, *space, filter, false));
            } else {
                constexpr fs::SaveDataSpaceId spaces[] = {
                    fs::SaveDataSpaceId::System, fs::SaveDataSpaceId::User, fs::SaveDataSpaceId::SafeMode,
                    fs::SaveDataSpaceId::ProperSystem, fs::SaveDataSpaceId::SdSystem, fs::SaveDataSpaceId::SdUser,
                };
                for (const auto id : spaces)
                    KUMO_TRY(ListSpace(out, id, filter, true));
            }
            std::sort(out.begin(), out.end(), [](const auto &lhs, const auto &rhs) {
                return std::tie(lhs.id, lhs.space, lhs.user_id.data[1], lhs.user_id.data[0]) <
                       std::tie(rhs.id, rhs.space, rhs.user_id.data[1], rhs.user_id.data[0]);
            });
            return 0;
        } catch (const std::bad_alloc &) {
            return fs::ResultAllocationMemoryFailed();
        }
    }

    Result ReadExtraData(fs::SaveDataExtraData *out, fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute) {
        KUMO_TRY(attribute.type == fs::SaveDataType::System ? CheckAttribute(attribute) : CheckApplicationAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);
        KUMO_RETURN(ReadExtraDataImpl(out, volume_fs.get(), space_id, attribute));
    }

    static Result ResolveSaveId(fs::SaveDataAttribute *out, fs::SaveDataSpaceId space, u64 id) {
        std::vector<fs::SaveDataInfo> entries;
        try {
            KUMO_TRY(ListSpace(entries, space, nullptr, false));
        } catch (const std::bad_alloc &) {
            return fs::ResultAllocationMemoryFailed();
        }
        bool found = false;
        for (const auto &info : entries) {
            if (info.id != id)
                continue;
            KUMO_UNLESS(!found, fs::ResultInvalidArgument());
            *out = {info.program_id, info.user_id, info.system_save_data_id, info.type, info.rank, info.index};
            found = true;
        }
        KUMO_UNLESS(found, fs::ResultTargetNotFound());
        return 0;
    }

    Result OperateSaveDataById(fs::SaveDataSpaceId space, u64 id, fs::SaveDataExtraData *out, const u32 *flags) {
        fat::Volume volume;
        KUMO_TRY(GetVolume(&volume, space));
        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(&volume_fs, volume));
        std::scoped_lock lock(g_mutex);

        fs::SaveDataAttribute attribute{};
        KUMO_TRY(ResolveSaveId(&attribute, space, id));
        if (out)
            return ReadExtraDataImpl(out, volume_fs.get(), space, attribute);
        if (!flags)
            return DeleteSaveDataImpl(volume_fs.get(), space, attribute);

        fs::SaveDataExtraData extra{};
        KUMO_TRY(ReadExtraDataImpl(&extra, volume_fs.get(), space, attribute));
        extra.flags = *flags;
        return WriteExtraDataImpl(volume_fs.get(), space, attribute, extra);
    }

    Result ExtendSaveData(fs::SaveDataSpaceId space, u64 id, s64 data_size, s64 journal_size) {
        KUMO_UNLESS(data_size >= 0 && journal_size >= 0 && data_size <= INT64_MAX - journal_size,
                    fs::ResultInvalidSize());
        fat::Volume drive;
        KUMO_TRY(GetVolume(&drive, space));
        std::shared_ptr<fs::fsa::IFileSystem> volume;
        KUMO_TRY(fat::OpenVolume(&volume, drive));
        std::scoped_lock lock(g_mutex);

        fs::SaveDataAttribute attribute{};
        KUMO_TRY(ResolveSaveId(&attribute, space, id));
        fs::SaveDataExtraData extra{};
        KUMO_TRY(ReadExtraDataImpl(&extra, volume.get(), space, attribute));
        KUMO_UNLESS(extra.available_size >= 0 && extra.journal_size >= 0 &&
                    data_size >= extra.available_size && journal_size >= extra.journal_size, fs::ResultInvalidSize());
        if (data_size == extra.available_size && journal_size == extra.journal_size)
            return 0;

        KUMO_TRY(CheckSaveFileUnlocked(*volume, space, attribute, LockFileName));
        fs::Path root;
        s64 free_space;
        KUMO_TRY(volume->GetFreeSpaceSize(&free_space, root));
        const s64 growth = (data_size - extra.available_size) + (journal_size - extra.journal_size);
        KUMO_UNLESS(growth <= free_space, fs::ResultNotEnoughFreeSpace());

        extra.available_size = data_size;
        extra.journal_size = journal_size;
        return WriteExtraDataImpl(volume.get(), space, attribute, extra);
    }

}
