#pragma once

#include <kumo/cloud/credential_file.hpp>
#include <switch.h>

#include <cerrno>

namespace kumo::cloud {

class ConfigFile {
  public:
    enum class WriteResult { Saved, Failed, Uncertain };

    constexpr ConfigFile(const char *path, const char *backup, const char *stage)
        : path_(path), backup_(backup), stage_(stage) {}

    bool Read(std::size_t limit, std::string &text) const {
        FILE *file = std::fopen(path_, "rb");
        if (!file && errno == ENOENT)
            return ReadFile(backup_, limit, text);
        if (!file)
            return false;
        std::fclose(file);
        return ReadFile(path_, limit, text);
    }

    WriteResult Save(std::string_view text) {
        if (uncertain_)
            return WriteResult::Uncertain;

        FILE *file = std::fopen(stage_, "wb");
        if (!file)
            return WriteResult::Failed;
        const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        if (std::fclose(file) || !written || R_FAILED(fsdevCommitDevice("system")))
            return WriteResult::Failed;

        // Retain the previous config across the gap between FAT renames.
        FILE *current = std::fopen(path_, "rb");
        if (current) {
            std::fclose(current);
            if ((std::remove(backup_) && errno != ENOENT) || std::rename(path_, backup_))
                return WriteResult::Failed;
        } else if (errno != ENOENT) {
            return WriteResult::Failed;
        }

        if (std::rename(stage_, path_))
            return WriteResult::Failed; // Boot can still read the previous config from backup_.
        if (R_FAILED(fsdevCommitDevice("system"))) {
            uncertain_ = true;
            return WriteResult::Uncertain;
        }
        return WriteResult::Saved;
    }

  private:
    const char *path_;
    const char *backup_;
    const char *stage_;
    bool uncertain_ = false;
};

} // namespace kumo::cloud
