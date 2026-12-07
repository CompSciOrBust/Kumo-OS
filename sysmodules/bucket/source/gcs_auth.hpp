#pragma once

#include <kumo/cloud/google_auth.hpp>
#include <optional>

namespace bucket::gcs {
class TokenSource {
  public:
    TokenSource() = default;

    explicit TokenSource(kumo::cloud::ServiceAccount account)
        : configured_(std::in_place, std::move(account), kumo::cloud::StorageScope) {}

    bool Get(std::int64_t wall_seconds, std::uint64_t monotonic_seconds, std::string &token);

  private:
    std::optional<kumo::cloud::GoogleServiceAccountToken> configured_;
    std::string token_;
    std::uint64_t refresh_at_ = 0;
};
} // namespace bucket::gcs
