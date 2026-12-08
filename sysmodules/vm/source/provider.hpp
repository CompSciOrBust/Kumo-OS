#pragma once

#include "config.hpp"
#include <vm/protocol.hpp>

namespace kumo::vm {

struct Reply {
    VmOperationResult result{.status = VmPending};
    std::string serial;
    VmState state = VmStateUnknown;
};

Reply Execute(const Target &target, const wire::Request &request);

} // namespace kumo::vm
