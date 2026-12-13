#pragma once

#include "vm_provider.hpp"

#include <deque>
#include <provision/protocol.hpp>

namespace kumo::provision {

class VmJobs {
public:
    explicit VmJobs(const Config &config) : config_(config) {}
    ~VmJobs();
    bool Start();
    Result Launch(const ProvisionRequestId &id, const wire::VmLaunchSpec &spec);
    Result Terminate(const ProvisionRequestId &id, const ProvisionVmRef &ref);
    Result Get(const ProvisionRequestId &id, ProvisionVmResult &out);
    Result Acknowledge(const ProvisionRequestId &id);

private:
    Result Queue(const VmIntent &intent);
    void Run();

    const Config &config_;
    Mutex mutex_{};
    CondVar ready_{};
    Thread thread_{};
    bool started_ = false;
    bool stopping_ = false;
    std::deque<std::string> queue_;
    std::string active_;
};

}
