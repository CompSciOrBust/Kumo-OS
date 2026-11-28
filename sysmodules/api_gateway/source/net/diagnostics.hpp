#pragma once

#include "../dispatch/mailbox.hpp"

#include <array>
#include <cstdint>

namespace agw::net {

struct Exchange {
    std::array<char, 33> request_id;
    std::uint32_t route;
    std::uint64_t generation;
    std::uint64_t received, sent;
    dispatch::Tick duration;
    routing::Method method;
    unsigned status;
    std::uint16_t close_code;
    bool secure, streamed, completed;
};

void Record(const Exchange& exchange);
void FlushDiagnostics();
void UpdateNetworkClock(dispatch::Tick now);
std::array<char, 30> HttpDate(dispatch::Tick now);

}
