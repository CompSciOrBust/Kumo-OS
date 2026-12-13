#pragma once

#include "config.hpp"

#include <kumo/cloud/config_file.hpp>
#include <kumo/ipc/object_server.hpp>
#include <vm/protocol.hpp>

#include <vector>

namespace kumo::vm {

class Registry {
public:
    bool Initialize();
    bool Find(std::string_view alias, Target &out) const;
    ipc::ObjectRef OpenConfigRoot();

private:
    class ConfigRoot;

    VmStatus Mutate(wire::ConfigCommand command, std::string_view input);

    mutable kumo::Mutex registry_mutex_;
    kumo::Mutex mutation_mutex_;
    std::vector<Target> targets_;
    rapidjson::Document live_config_;
    rapidjson::Document saved_config_;
    cloud::ConfigFile file_{"system:/vm/config.json", "system:/vm/config.bak", "system:/vm/config.tmp"};
};

} // namespace kumo::vm
