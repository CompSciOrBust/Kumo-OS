#pragma once

#include <kumo/cloud/google_credentials.hpp>
#include <utility>

namespace kumo::cloud {

inline constexpr char GoogleTokenUrl[] = "https://oauth2.googleapis.com/token";
using GoogleTokenExchange = bool (*)(const std::string &form, std::string &response);

// Parses and validates a provisioned Google service-account key.
bool ValidateGoogleServiceAccount(std::string_view text, ServiceAccount &out);

// Loads and validates a provisioned Google service-account key.
bool LoadGoogleServiceAccount(const std::string &path, ServiceAccount &out);

class GoogleServiceAccountToken {
  public:
    GoogleServiceAccountToken(ServiceAccount account, std::string_view scope)
        : account_(std::move(account)), scope_(scope) {}

    // Uses wall time for JWT claims and monotonic time for the cache lifetime.
    bool Get(std::int64_t wall, std::uint64_t monotonic, GoogleTokenExchange exchange, std::string &token);

    const std::string &Email() const { return account_.email; }
    bool Sign(std::string_view input, std::string &signature) const;

  private:
    ServiceAccount account_;
    std::string scope_, token_;
    std::uint64_t refresh_at_ = 0;
};

} // namespace kumo::cloud
