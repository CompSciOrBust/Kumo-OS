#pragma once

#include "config.hpp"

#include <string_view>

namespace kumo::provision {
struct VmIntent {
    ProvisionRequestId id{};
    char alias[65]{}; // Empty for termination.
    VmTemplate launch{}; // Resolved template, or termination target.
};

struct VmCheckpoint {
    ProvisionVmRef vm{};
    char operation[96]{};
};

class VmProgress {
public:
    virtual ~VmProgress() = default;
    // Commit the submission marker before making a cloud mutation.
    virtual bool MarkSubmitted() = 0;
    virtual bool SaveCheckpoint(const VmCheckpoint &checkpoint) = 0;
};

bool VmRegion(std::string_view value);
bool VmProject(std::string_view value);
bool VmGceName(std::string_view value);
bool VmEc2Id(std::string_view value, std::string_view prefix);
bool VmDigits(std::string_view value, size_t limit);
bool ValidVmRef(const ProvisionVmRef &ref);

ProvisionVmResult ExecuteVm(const Config &config, const VmIntent &intent, bool submitted,
                            const VmCheckpoint &checkpoint, VmProgress &progress);
}
