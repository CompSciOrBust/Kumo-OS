#include "fs_filesystem.hpp"
#include "fs_save_data.hpp"
#include "fs_save_filesystem.hpp"
#include "../fat/fs_fat_volumes.hpp"
#include "../partition/fs_partitions.hpp"

namespace kumo::horizon::hzfs::savedata {

    namespace {

        constexpr const char SaveDirectory[] = "/save";
        constexpr const char ExtraDataName[] = "extra";
        constexpr const char LockFileName[]  = ".lock";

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

        /* Keep the original ID-based path for system saves. */
        void MakeSavePath(char *dst, size_t dst_size, fs::SaveDataSpaceId space, const fs::SaveDataAttribute &attribute, const char *leaf = nullptr) {
            int len;
            if (attribute.type != fs::SaveDataType::System) {
                len = std::snprintf(dst, dst_size, "%s/app_%02x_%02x_%016" PRIx64 "_%016" PRIx64 "%016" PRIx64 "_%02x_%04x",
                                    SaveDirectory, static_cast<unsigned>(space), static_cast<unsigned>(attribute.type),
                                    attribute.program_id.value, attribute.user_id.data[1], attribute.user_id.data[0],
                                    static_cast<unsigned>(attribute.rank), static_cast<unsigned>(attribute.index));
            } else if (attribute.user_id == fs::InvalidUserId) {
                len = std::snprintf(dst, dst_size, "%s/%016" PRIx64, SaveDirectory, attribute.system_save_data_id);
            } else {
                len = std::snprintf(dst, dst_size, "%s/%016" PRIx64 "_%016" PRIx64 "%016" PRIx64, SaveDirectory, attribute.system_save_data_id, attribute.user_id.data[1], attribute.user_id.data[0]);
            }
            if (leaf != nullptr) {
                len += std::snprintf(dst + len, dst_size - len, "/%s", leaf);
            }
            KUMO_ASSERT(len > 0 && static_cast<size_t>(len) < dst_size);
        }

        Result MakePath(fs::Path *out, const char *path) {
            KUMO_RETURN(out->InitializeWithNormalization(path));
        }

        /* A save data exists once its extra data has been written, which is the last step of creating it. */
        Result ReadExtraDataImpl(fs::SaveDataExtraData *out, fs::fsa::IFileSystem *volume_fs, fs::SaveDataSpaceId space, const fs::SaveDataAttribute &attribute) {
            char path[SavePathLengthMax];
            MakeSavePath(path, sizeof(path), space, attribute, ExtraDataName);

            fs::Path fs_path;
            KUMO_TRY(MakePath(std::addressof(fs_path), path));

            std::unique_ptr<fs::fsa::IFile> file;
            { const Result rc = volume_fs->OpenFile(std::addressof(file), fs_path, fs::OpenMode_Read); KUMO_TRY(rc == fs::ResultPathNotFound() ? fs::ResultTargetNotFound() : rc); }

            size_t read;
            KUMO_TRY(file->Read(std::addressof(read), 0, out, sizeof(*out), fs::ReadOption()));
            KUMO_UNLESS(read == sizeof(*out), fs::ResultTargetNotFound());
            KUMO_SUCCEED();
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
            MakeSavePath(path, sizeof(path), space, attribute, meta.type == 1 ? "meta1" : "meta2");
            fs::Path meta_path;
            KUMO_TRY(MakePath(std::addressof(meta_path), path));
            KUMO_TRY(volume_fs->CreateFile(meta_path, meta.size, 0));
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
        KUMO_UNLESS(creation_info.size >= 0 && creation_info.journal_size >= 0, fs::ResultInvalidSize());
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

        {
            auto extra_data = fs::AllocateShared<fs::SaveDataExtraData>();
            KUMO_UNLESS(extra_data != nullptr, fs::ResultAllocationMemoryFailedInFileSystemProxyImplA());
            KUMO_TRY(ReadExtraDataImpl(extra_data.get(), volume_fs.get(), space_id, attribute));
        }

        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space_id, attribute);

        fs::Path fs_path;
        KUMO_TRY(MakePath(std::addressof(fs_path), path));

        auto directory_fs = fs::AllocateShared<fs::fsa::SubDirectoryFileSystem>(std::move(volume_fs));
        KUMO_UNLESS(directory_fs != nullptr, fs::ResultAllocationMemoryFailedInFileSystemProxyImplA());
        KUMO_TRY(directory_fs->Initialize(fs_path));

        return MountJournal(out, std::move(directory_fs), read_only);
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

    Result DeleteSaveData(fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute) {
        KUMO_TRY(attribute.type == fs::SaveDataType::System ? CheckAttribute(attribute) : CheckApplicationAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);

        char path[SavePathLengthMax];
        MakeSavePath(path, sizeof(path), space_id, attribute);

        fs::Path fs_path;
        KUMO_TRY(MakePath(std::addressof(fs_path), path));

        /* A mounted save data holds its lock file open for writing, so a second such open fails. */
        /* Check before deleting anything: a recursive delete would stop at the lock file, but only after removing other files. */
        {
            char lock_path[SavePathLengthMax];
            MakeSavePath(lock_path, sizeof(lock_path), space_id, attribute, LockFileName);

            fs::Path lock_fs_path;
            KUMO_TRY(MakePath(std::addressof(lock_fs_path), lock_path));

            std::unique_ptr<fs::fsa::IFile> lock_file;
            const Result rc = volume_fs->OpenFile(&lock_file, lock_fs_path, fs::OpenMode_ReadWrite);
            KUMO_UNLESS(R_SUCCEEDED(rc) || rc == fs::ResultPathNotFound(), fs::ResultTargetLocked());
        }

        { const Result rc = volume_fs->DeleteDirectoryRecursively(fs_path); KUMO_TRY(rc == fs::ResultPathNotFound() ? fs::ResultTargetNotFound() : rc); }
        KUMO_SUCCEED();
    }

    Result ReadExtraData(fs::SaveDataExtraData *out, fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute) {
        KUMO_TRY(CheckAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);
        KUMO_RETURN(ReadExtraDataImpl(out, volume_fs.get(), space_id, attribute));
    }

    Result WriteExtraDataFlags(fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute, u32 flags) {
        KUMO_TRY(CheckAttribute(attribute));

        fat::Volume volume;
        KUMO_TRY(GetVolume(std::addressof(volume), space_id));

        std::shared_ptr<fs::fsa::IFileSystem> volume_fs;
        KUMO_TRY(fat::OpenVolume(std::addressof(volume_fs), volume));

        std::scoped_lock lk(g_mutex);

        auto extra_data = fs::AllocateShared<fs::SaveDataExtraData>();
        KUMO_UNLESS(extra_data != nullptr, fs::ResultAllocationMemoryFailedInFileSystemProxyImplA());
        KUMO_TRY(ReadExtraDataImpl(extra_data.get(), volume_fs.get(), space_id, attribute));

        extra_data->flags = flags;
        KUMO_RETURN(WriteExtraDataImpl(volume_fs.get(), space_id, attribute, *extra_data));
    }

}
