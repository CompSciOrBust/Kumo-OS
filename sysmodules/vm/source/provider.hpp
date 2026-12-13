#pragma once

#include "config.hpp"
#include <vm/protocol.hpp>

namespace kumo::vm {

struct Reply {
    VmOperationResult result{.status = VmPending};
    std::string serial;
    VmState state = VmStateUnknown;
    VmInfo info{};
    std::unique_ptr<VmUsageHistory> usage;
};

Reply Execute(const Target &target, const wire::Request &request);
VmStatus ResolveUsageWindow(VmUsageWindow &window);
Reply ExecuteUsage(const Target &target, const wire::UsageRequest &request);

} // namespace kumo::vm
