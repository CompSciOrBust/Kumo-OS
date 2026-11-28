#pragma once

#include "gcs_credentials.hpp"
#include <cstdint>
#include <string>

namespace bucket::gcs {
class TokenSource {
  public:
    TokenSource() : metadata_(true) {}

    explicit TokenSource(ServiceAccount credentials) : credentials_(std::move(credentials)) {}

    // Uses wall time for JWT claims and monotonic time for the cache lifetime.
    bool Get(std::int64_t wall_seconds, std::uint64_t monotonic_seconds, std::string &token);

  private:
    bool metadata_ = false;
    ServiceAccount credentials_;
    std::string token_;
    std::uint64_t refresh_at_ = 0;
};
} // namespace bucket::gcs
