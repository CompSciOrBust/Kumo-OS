#include "resource_limits.hpp"
#include "memory_budget.hpp"

#include <array>
#include <kumo/assert.hpp>

namespace pm {
namespace {

constexpr std::array resources{
    LimitableResource_Memory, LimitableResource_Threads, LimitableResource_Events,
    LimitableResource_TransferMemories, LimitableResource_Sessions,
};
constexpr u64 PageSize = 4096;
Handle system_limit = INVALID_HANDLE;
Handle application_limit = INVALID_HANDLE;
Handle applet_limit = INVALID_HANDLE;
u64 initial_system_memory = 0;
u64 initial_application_memory = 0;
u64 current_memory_boost = 0;
u64 initial_system_threads = 0;
u64 initial_application_threads = 0;
u64 initial_applet_threads = 0;

Result SetGroupLimits(Handle limit, const std::array<u64, resources.size()> &values) {
    for (size_t i = 0; i < resources.size(); ++i) {
        const Result rc = svcSetResourceLimitLimitValue(limit, resources[i], values[i]);
        if (R_FAILED(rc))
            return rc;
    }
    return 0;
}

}

Result InitializeResourceLimits() {
    u64 limit = 0;
    KUMO_ABORT_RESULT(svcGetInfo(&limit, InfoType_ResourceLimit, INVALID_HANDLE, 0));
    system_limit = static_cast<Handle>(limit);

    s64 system_memory = 0;
    s64 system_threads = 0;
    KUMO_ABORT_RESULT(svcGetResourceLimitLimitValue(&system_memory, system_limit, LimitableResource_Memory));
    KUMO_ABORT_RESULT(svcGetResourceLimitLimitValue(&system_threads, system_limit, LimitableResource_Threads));
    initial_system_memory = system_memory;
    initial_system_threads = system_threads;

    u64 applet_memory = 0;
    KUMO_ABORT_RESULT(svcGetSystemInfo(&initial_application_memory, SystemInfoType_TotalPhysicalMemorySize,
                                      INVALID_HANDLE, PhysicalMemorySystemInfo_Application));
    KUMO_ABORT_RESULT(svcGetSystemInfo(&applet_memory, SystemInfoType_TotalPhysicalMemorySize,
                                      INVALID_HANDLE, PhysicalMemorySystemInfo_Applet));
    // On HorizonUEFI's unified pool these are accounting budgets within the same physical pool.
    if (initial_application_memory == 0 && applet_memory == 0) {
        const u64 system_pages = initial_system_memory / PageSize;
        initial_application_memory = (system_pages * SharedApplicationMemoryPercent / 100) * PageSize;
        applet_memory = (system_pages * SharedAppletMemoryPercent / 100) * PageSize;
        const u64 reserved_memory = initial_application_memory + applet_memory;
        if (reserved_memory != 0) {
            initial_system_memory -= reserved_memory;
            KUMO_ABORT_RESULT(svcSetResourceLimitLimitValue(system_limit, LimitableResource_Memory,
                                                           initial_system_memory));
        }
    }

    initial_application_threads = 96;
    initial_applet_threads = 96;
    KUMO_ABORT_RESULT(svcCreateResourceLimit(&application_limit));
    KUMO_ABORT_RESULT(svcCreateResourceLimit(&applet_limit));
    KUMO_ABORT_RESULT(SetGroupLimits(application_limit, {initial_application_memory, initial_application_threads,
                                                        128, 32, 96}));
    return SetGroupLimits(applet_limit, {applet_memory, initial_applet_threads, 256, 32, 128});
}

Handle ResourceLimitFor(ProcessGroup group) {
    switch (group) {
        case ProcessGroup::Application: return application_limit;
        case ProcessGroup::Applet: return applet_limit;
        case ProcessGroup::System: return system_limit;
    }
    return INVALID_HANDLE;
}

Result ReadAppletLimits(bool peak, PmResourceLimitValues &out) {
    std::array<s64, resources.size()> values{};
    const auto read = peak ? svcGetResourceLimitPeakValue : svcGetResourceLimitCurrentValue;
    for (size_t i = 0; i < resources.size(); ++i) {
        const Result rc = read(&values[i], applet_limit, resources[i]);
        if (R_FAILED(rc))
            return rc;
    }
    out = {static_cast<u64>(values[0]), static_cast<u32>(values[1]), static_cast<u32>(values[2]),
           static_cast<u32>(values[3]), static_cast<u32>(values[4])};
    return 0;
}

Result BoostSystemMemory(u64 bytes) {
    if (bytes > initial_application_memory || (bytes & (PageSize - 1)) != 0)
        return KERNELRESULT(InvalidSize);
    if (bytes == current_memory_boost)
        return 0;

    // Shrink the donor before growing the recipient to preserve the combined budget.
    const bool growing = bytes > current_memory_boost;
    const Handle donor = growing ? application_limit : system_limit;
    const Handle recipient = growing ? system_limit : application_limit;
    const u64 donor_target = growing ? initial_application_memory - bytes : initial_system_memory + bytes;
    const u64 recipient_target = growing ? initial_system_memory + bytes : initial_application_memory - bytes;
    const Result shrink = svcSetResourceLimitLimitValue(donor, LimitableResource_Memory, donor_target);
    if (R_FAILED(shrink))
        return shrink;
    const Result grow = svcSetResourceLimitLimitValue(recipient, LimitableResource_Memory, recipient_target);
    if (R_FAILED(grow)) {
        const u64 previous = growing ? initial_application_memory - current_memory_boost
                                     : initial_system_memory + current_memory_boost;
        KUMO_ABORT_RESULT(svcSetResourceLimitLimitValue(donor, LimitableResource_Memory, previous));
        return grow;
    }
    current_memory_boost = bytes;
    return 0;
}

Result BoostApplicationThreads() {
    return svcSetResourceLimitLimitValue(application_limit, LimitableResource_Threads, initial_application_threads * 2);
}

Result BoostSystemThreads() {
    const Result rc = svcSetResourceLimitLimitValue(system_limit, LimitableResource_Threads, initial_system_threads + 96);
    if (R_FAILED(rc))
        return rc;
    return svcSetResourceLimitLimitValue(applet_limit, LimitableResource_Threads, initial_applet_threads * 2);
}

}
