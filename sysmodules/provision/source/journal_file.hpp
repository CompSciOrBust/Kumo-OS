#pragma once

#include <switch.h>
#include <cerrno>
#include <cstdio>
#include <string>

namespace kumo::provision {

enum class ReadStatus { Present, Missing, Error };

template <typename T>
ReadStatus Read(const std::string &path, T &record) {
    auto *file = std::fopen(path.c_str(), "rb");
    if (!file)
        return errno == ENOENT ? ReadStatus::Missing : ReadStatus::Error;
    const bool valid = std::fread(&record, 1, sizeof(record), file) == sizeof(record) &&
                       std::fgetc(file) == EOF && std::feof(file) && !std::ferror(file);
    return std::fclose(file) == 0 && valid ? ReadStatus::Present : ReadStatus::Error;
}

template <typename T>
bool Save(const std::string &path, const T &record, const char *stage) {
    auto *file = std::fopen(stage, "wb");
    if (!file)
        return false;
    const bool written = std::fwrite(&record, 1, sizeof(record), file) == sizeof(record);
    return std::fclose(file) == 0 && written && R_SUCCEEDED(fsdevCommitDevice("system")) &&
           std::rename(stage, path.c_str()) == 0 && R_SUCCEEDED(fsdevCommitDevice("system"));
}

} // namespace kumo::provision
