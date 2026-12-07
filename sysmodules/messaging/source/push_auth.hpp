#pragma once

#include "config.hpp"

#include <kumo/mutex.hpp>

namespace messaging {

Result InitializeMessagingCrypto();

enum class Authentication { Valid, Invalid, Unavailable };

class PushAuth {
  public:
    ~PushAuth();
    Result Start();
    Authentication Verify(std::string_view token, const PushConfig &config);

  private:
    struct Key {
        std::string id;
        std::string der;
        std::size_t signature_bytes;
    };

    void Refresh();
    bool LoadKeys(std::vector<Key> &out, u64 &valid_for);

    kumo::Mutex mutex_;
    CondVar changed_{};
    Thread thread_{};
    bool started_ = false;
    bool stopping_ = false;
    u64 expires_at_ = 0;
    std::vector<Key> keys_;
};

} // namespace messaging
