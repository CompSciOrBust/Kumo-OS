/*
 * Directory-backed save data.
 *
 * Each save data is a directory under "/save" on the FAT volume of its
 * space (SYSTEM, USER, SAFE or the SD card), holding:
 *
 *   0/       the committed contents
 *   1/       the working copy that clients read and write
 *   old/     the previous committed contents during publication
 *   .lock    held open while the save data is mounted
 *   extra    its fs::SaveDataExtraData (owner, flags, sizes)
 *
 * Commit copies the working directory via the staging directory (_/) and
 * publishes it by renaming the staging directory to 0/.
 *
 * File sizes count toward the configured data capacity. Journal copies use the backing volume.
 */
#pragma once
#include "fs_filesystem.hpp"
#include <vector>

namespace kumo::horizon::hzfs::savedata {

    /* Create an empty system save data. Fails with fs::ResultPathAlreadyExists if it exists. */
    Result CreateSystemSaveData(const fs::SaveDataAttribute &attribute, const fs::SaveDataCreationInfo &creation_info);

    /* Mount a system save data. Fails with fs::ResultTargetNotFound if it does not exist, fs::ResultTargetLocked if it is mounted. */
    Result OpenSystemSaveData(std::shared_ptr<fs::fsa::IFileSystem> *out, fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute);

    Result CreateApplicationSaveData(const fs::SaveDataAttribute &attribute, const fs::SaveDataCreationInfo &creation_info,
                                     const fs::SaveDataMetaInfo &meta);
    Result OpenApplicationSaveData(std::shared_ptr<fs::fsa::IFileSystem> *out, fs::SaveDataSpaceId space_id,
                                   const fs::SaveDataAttribute &attribute, bool read_only);

    Result OpenSaveDataMetaFile(std::unique_ptr<fs::fsa::IFile> *out,
                                std::shared_ptr<fs::fsa::IFileSystem> *out_owner, fs::SaveDataSpaceId space,
                                const fs::SaveDataAttribute &attribute, u32 type);

    /* Delete a save data and everything in it. */
    Result DeleteSaveData(fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute);

    Result ReadExtraData(fs::SaveDataExtraData *out, fs::SaveDataSpaceId space_id, const fs::SaveDataAttribute &attribute);

    Result ListSaveData(std::vector<fs::SaveDataInfo> &out, std::optional<fs::SaveDataSpaceId> space,
                        const fs::SaveDataFilter *filter = nullptr);

    Result ExtendSaveData(fs::SaveDataSpaceId space, u64 id, s64 data_size, s64 journal_size);
    Result OperateSaveDataById(fs::SaveDataSpaceId space, u64 id, fs::SaveDataExtraData *out, const u32 *flags);

    /* The attribute of the system save data with this ID that belongs to no user. */
    constexpr fs::SaveDataAttribute MakeSystemSaveDataAttribute(u64 save_data_id) {
        return {.system_save_data_id = save_data_id, .type = fs::SaveDataType::System};
    }

}
