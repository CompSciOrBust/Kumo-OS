#pragma once

#include "config.hpp"
#include "publisher.hpp"
#include "push_gateway.hpp"
#include "subscriber.hpp"

#include <kumo/cloud/config_file.hpp>
#include <mutex>

namespace messaging {

struct Runtime {
    Config config;
    PublishWorker publish;
    Receiver receiver;
    PushGateway push{receiver};
    std::mutex registry_mutex;
    std::mutex mutation_mutex;
    rapidjson::Document live_config;
    rapidjson::Document saved_config;
    kumo::cloud::ConfigFile file{"system:/messaging/config.json", "system:/messaging/config.bak",
                                "system:/messaging/config.tmp"};
};

bool InitializeRuntime(Runtime &runtime, std::string &diagnostic);
kumo::ipc::ObjectRef OpenConfigRoot(Runtime &runtime);

} // namespace messaging
