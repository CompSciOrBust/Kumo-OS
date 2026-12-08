#pragma once

#include "config.hpp"
#include "gcs_backend.hpp"
#include <kumo/ipc/object_server.hpp>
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
    bool save_uncertain = false;
};

bool InitializeRuntime(Runtime &runtime, std::string &diagnostic);
kumo::ipc::ObjectRef OpenConfigRoot(Runtime *runtime);
kumo::ipc::ObjectRef OpenRoot(Runtime *runtime);
} // namespace bucket
