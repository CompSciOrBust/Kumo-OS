#pragma once

#include "push_auth.hpp"
#include "sns_auth.hpp"
#include "subscriber.hpp"

#include <atomic>

namespace messaging {

class PushGateway {
  public:
    explicit PushGateway(Receiver &receiver) : receiver_(receiver) {}
    ~PushGateway();
    Result Start(const Config &config);
    bool Ready() const { return ready_.load(); }

  private:
    void Run();

    Receiver &receiver_;
    PushAuth auth_;
    SnsAuth sns_auth_;
    std::vector<const SubscriptionConfig *> routes_;
    Thread thread_{};
    bool started_ = false;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> ready_{false};
};

} // namespace messaging
