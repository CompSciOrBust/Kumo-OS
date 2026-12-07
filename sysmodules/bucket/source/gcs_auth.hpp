#pragma once

#include <bucket/protocol.hpp>
#include <kumo/cloud/google_auth.hpp>
#include <optional>

namespace bucket::gcs {
class TokenSource {
  public:
    TokenSource() = default;

    explicit TokenSource(kumo::cloud::ServiceAccount account)
        : configured_(std::in_place, std::move(account), kumo::cloud::StorageScope) {}

    std::string_view SignerEmail() const { return configured_ ? configured_->Email() : std::string_view{}; }

    Error Sign(std::string_view signer, std::string_view input, const std::string &authorization,
               std::string &signature);
    bool Get(std::int64_t wall_seconds, std::uint64_t monotonic_seconds, std::string &token);

  private:
    std::optional<kumo::cloud::GoogleServiceAccountToken> configured_;
    std::string token_;
    std::uint64_t refresh_at_ = 0;
};
} // namespace bucket::gcs
