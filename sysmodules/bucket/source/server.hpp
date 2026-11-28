#pragma once

#include "config.hpp"
#include "gcs_backend.hpp"
#include <kumo/ipc/object_server.hpp>
#include <memory>
#include <mutex>
#include <vector>

namespace bucket {
struct RuntimeCredential {
    std::string name;
    std::unique_ptr<gcs::Backend> backend;
    std::mutex mutex;
};

struct Runtime {
    Config config;
    std::vector<std::unique_ptr<RuntimeCredential>> credentials;
};

kumo::ipc::ObjectRef OpenRoot(Runtime *runtime);
} // namespace bucket
