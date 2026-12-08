#include <kumo/cloud/config_settings.hpp>
#include <kumo/cloud_metadata.hpp>

#include <algorithm>
#include <array>

namespace kumo::cloud {

ConfigSettings MakeConfigSettings() {
    return ConfigSettings([deadline = u64{0}](std::string_view key, std::string &out) mutable {
        constexpr u64 Second = 1'000'000'000;
        constexpr u32 AtmosphereHasService = 65100;
        const auto now = [] { return armTicksToNs(armGetSystemTick()); };
        if (!deadline)
            deadline = now() + 30 * Second;
        const auto name = smEncodeName(cloud_metadata::SettingsServiceName);
        while (now() < deadline) {
            u8 present = 0;
            if (R_FAILED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService, name, present)))
                return false;
            if (present) {
                std::array<char, cloud_metadata::MaxSettingValueBytes + 1> buffer{};
                CloudMetadataOutput reply{};
                const auto rc = kumo::cloudMetadataGetSetting(key, buffer, reply);
                if (R_SUCCEEDED(rc)) {
                    out.assign(buffer.data(), reply.bytes_written);
                    return true;
                }
                if (rc != MAKERESULT(cloud_metadata::ResultModule, u32(cloud_metadata::Error::Unavailable)) &&
                    rc != MAKERESULT(cloud_metadata::ResultModule, u32(cloud_metadata::Error::ResourceExhausted)))
                    return false;
            }
            const auto time = now();
            if (time < deadline)
                svcSleepThread(std::min(Second / 2, deadline - time));
        }
        return false;
    });
}

} // namespace kumo::cloud
