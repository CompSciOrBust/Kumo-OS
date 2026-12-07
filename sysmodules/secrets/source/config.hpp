#pragma once

#include <kumo/cloud/credential_config.hpp>
#include <cstdint>
#include <memory>
#include <vector>

namespace kumo::cloud { class ConfigSettings; }

namespace secrets {

inline constexpr std::size_t MaxConfigBytes = 64 * 1024;

struct Identity;

struct Resource {
    kumo::cloud::Cloud cloud;
    std::string secret, region, version;
    kumo::cloud::CredentialConfig credential;
    std::vector<std::uint64_t> allowed_program_ids;
    std::shared_ptr<Identity> identity;
};

using Config = std::map<std::string, Resource, std::less<>>;

bool ParseConfig(std::string_view text, Config &out, std::string &invalid_alias,
                 kumo::cloud::ConfigSettings *settings = nullptr);

} // namespace secrets
