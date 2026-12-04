#pragma once

#include <switch.h>

namespace messaging {

// Atmosphère's service presence probe avoids deferring a worker indefinitely
// when an optional service was omitted from the image.
inline bool HasService(const char *name) {
    constexpr u32 AtmosphereHasService = 65100;
    const auto service = smEncodeName(name);
    u8 present = 0;
    return R_SUCCEEDED(tipcDispatchInOut(smGetServiceSessionTipc(), AtmosphereHasService, service, present)) &&
           present;
}

} // namespace messaging
