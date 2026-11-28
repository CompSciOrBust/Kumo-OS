#include "assets.hpp"

#include <agw/runtime.hpp>
#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <switch.h>

namespace {
constexpr std::uint64_t RetryDelayNs = 10'000'000;
constexpr std::size_t StreamBlockSize = 4096;

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
using HandlerContext = agw::sdk::HttpContext;

assets::Config config;

File OpenAsset(std::string_view path, std::string &resolved_path) {
    if (!assets::Resolve(config, path, resolved_path))
        return File(nullptr, &std::fclose);

    return File(std::fopen(resolved_path.c_str(), "rb"), &std::fclose);
}

bool GetFileSize(std::FILE *file, long &size) {
    if (std::fseek(file, 0, SEEK_END) != 0)
        return false;

    size = std::ftell(file);
    return size >= 0 && std::fseek(file, 0, SEEK_SET) == 0;
}

bool IsCancelled(HandlerContext &context) {
    bool cancelled = false;
    return R_FAILED(context.Cancelled(cancelled)) || cancelled;
}

Result BeginResponse(HandlerContext &context, std::uint16_t status,
                     std::string_view path, std::uint64_t size) {
    Result result;
    do {
        result = context.BeginStream(status, assets::MediaType(path), size);
        if (result == agw::sdk::WouldBlock)
            svcSleepThread(RetryDelayNs);
    } while (result == agw::sdk::WouldBlock && !IsCancelled(context));
    return result;
}

Result WriteBlock(HandlerContext &context, std::span<const std::byte> block) {
    Result result;
    do {
        result = context.WriteStream(block);
        if (result == agw::sdk::WouldBlock)
            svcSleepThread(RetryDelayNs);
    } while (result == agw::sdk::WouldBlock && !IsCancelled(context));
    return result;
}

void StreamFile(HandlerContext &context, std::FILE *file, long size) {
    std::array<std::byte, StreamBlockSize> buffer{};
    long remaining = size;

    while (remaining > 0 && !IsCancelled(context)) {
        const auto wanted = std::min(static_cast<std::size_t>(remaining), buffer.size());
        const auto count = std::fread(buffer.data(), 1, wanted, file);
        if (count != wanted || R_FAILED(WriteBlock(context, std::span(buffer).first(count))))
            break;
        remaining -= static_cast<long>(count);
    }

    context.EndStream(remaining != 0);
}

AGW_GET(1, "/", ServeAsset) {
    std::string path;
    auto file = OpenAsset(context.request.path, path);
    std::uint16_t status = 200;

    if (!file && !config.not_found_file.empty()) {
        status = 404;
        file = OpenAsset("/" + config.not_found_file, path);
    }
    if (!file) {
        context.Send(404, "text/plain", "Not found");
        return;
    }

    long size = 0;
    if (!GetFileSize(file.get(), size)) {
        context.Send(500, "text/plain", "File error");
        return;
    }
    if (R_FAILED(BeginResponse(context, status, path, static_cast<std::uint64_t>(size))))
        return;

    StreamFile(context, file.get(), size);
}

constexpr auto routes = agw::sdk::MakeRouteRegistry(ServeAsset_route);
auto runtime = agw::sdk::MakeRuntime(routes);

bool LoadConfig() {
    File file(std::fopen("system:/asset_controller/config.json", "rb"), &std::fclose);
    if (!file)
        return false;

    std::array<char, 4097> data{};
    const auto size = std::fread(data.data(), 1, data.size(), file.get());
    if (size == data.size() || std::ferror(file.get()))
        return false;

    return assets::ParseConfig(std::string_view(data.data(), size), config);
}

bool MountVolume(const std::string &volume) {
    FsFileSystem filesystem{};
    Result result;

    if (volume == "sdmc") {
        result = fsOpenSdCardFileSystem(&filesystem);
    } else {
        auto partition = FsBisPartitionId_CalibrationFile;
        if (volume == "system")
            partition = FsBisPartitionId_System;
        else if (volume == "user")
            partition = FsBisPartitionId_User;
        else if (volume == "safe")
            partition = FsBisPartitionId_SafeMode;
        result = fsOpenBisFileSystem(&filesystem, partition, "");
    }

    if (R_FAILED(result))
        return false;
    if (fsdevMountDevice(volume.c_str(), filesystem) >= 0)
        return true;

    fsFsClose(&filesystem);
    return false;
}
} // namespace

int main() {
    if (R_FAILED(fsInitialize()))
        return 1;
    if (!MountVolume("system")) {
        fsExit();
        return 1;
    }

    if (!LoadConfig()) {
        constexpr char message[] =
            "[asset_controller] invalid or missing system:/asset_controller/config.json\n";
        svcOutputDebugString(message, sizeof(message) - 1);
        fsdevUnmountDevice("system");
        fsExit();
        return 1;
    }

    const bool separate_volume = config.volume != "system";
    if (separate_volume && !MountVolume(config.volume)) {
        fsdevUnmountDevice("system");
        fsExit();
        return 1;
    }

    const auto result = runtime.Run();
    if (separate_volume)
        fsdevUnmountDevice(config.volume.c_str());
    fsdevUnmountDevice("system");
    fsExit();
    return R_FAILED(result) ? 1 : 0;
}
