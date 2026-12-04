#pragma once

#include <switch.h>
#include <array>
#include <string>

namespace remote_installer {

constexpr size_t MaxArchive = 256 * 1024 * 1024;
enum class Action { Install, Uninstall, Start, Stop };

struct Archive {
    std::string path;
    u64 size{};
    u64 program{};
    std::array<u8, 32> hash{};
    NcmContentId id{};
};

struct Metadata {
    NcmContentMetaHeader header{};
    NcmContentInfo contents[2]{};
};

struct Job {
    Action action{};
    u64 program{};
    Archive program_nca;
    Archive meta_nca;
    NcmContentMetaKey key{};
    Metadata metadata{};
    std::string arguments;
};

struct Outcome {
    const char *state = "failed";
    const char *phase = "";
    Result result{};
    u32 version{};
    u64 pid{};
    Result recovery{};
};

bool Inspect(Job &job);
Outcome Execute(const Job &job);
Result Recover();

} // namespace remote_installer
