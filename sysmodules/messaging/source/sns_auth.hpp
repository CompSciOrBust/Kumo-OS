#pragma once
#include "sns_message.hpp"
#include "push_auth.hpp"

namespace messaging {
// Certificate fetches and subscription confirmation never block the gateway dispatcher.
class SnsAuth {
  public:
    ~SnsAuth();
    Result Start();
    Authentication Verify(const SnsMessage &message);
    Status Confirm(const SnsMessage &message, const RequestCredential *identity);

  private:
    struct Certificate {
        std::string url, pem;
        u64 expires = 0;
        bool running = false;
    };

    struct Confirmation {
        std::string topic, token;
        const RequestCredential *identity;
        Status status = Status::Pending;
        u64 retry_at = 0, expires = 0;
        bool running = false;
    };

    void Run();
    kumo::Mutex mutex_;
    CondVar changed_{};
    Thread thread_{};
    bool started_ = false, stopping_ = false;
    std::vector<Certificate> certificates_;
    std::vector<Confirmation> confirmations_;
};
} // namespace messaging
