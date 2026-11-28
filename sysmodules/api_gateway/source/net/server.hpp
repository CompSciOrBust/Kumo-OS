#pragma once

#include "../config/config.hpp"
#include "../tls/server_tls.hpp"

#include <cstdint>

namespace agw::net {

// Runs the acceptor, connection workers, and gateway controller service.
int Run(const Config& config, tls::Context& tls, std::uint32_t primary_address, std::uint64_t nonce);

}
