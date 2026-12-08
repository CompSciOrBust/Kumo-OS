#pragma once

#include "config.hpp"
#include "gcs_backend.hpp"
#include <kumo/ipc/object_server.hpp>
#include <kumo/cloud/config_file.hpp>
#include <memory>
#include <mutex>
#include <vector>

namespace bucket {
struct RuntimeCredential {
    std::unique_ptr<gcs::Backend> backend;
    std::mutex mutex;
};

struct Runtime {
    Config config;
    std::vector<std::shared_ptr<RuntimeCredential>> credentials;
    std::mutex registry_mutex;
    std::mutex mutation_mutex;
    rapidjson::Document live_config;
    rapidjson::Document saved_config;
    kumo::cloud::ConfigFile file{"system:/bucket/config.json", "system:/bucket/config.bak",
                                "system:/bucket/config.tmp"};
};

bool InitializeRuntime(Runtime &runtime, std::string &diagnostic);
kumo::ipc::ObjectRef OpenConfigRoot(Runtime *runtime);
kumo::ipc::ObjectRef OpenRoot(Runtime *runtime);
} // namespace bucket
