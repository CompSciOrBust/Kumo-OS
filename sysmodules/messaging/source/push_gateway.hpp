#pragma once

#include "push_auth.hpp"
#include "sns_auth.hpp"
#include "subscriber.hpp"

#include <atomic>
#include <mutex>

namespace messaging {

class PushGateway {
  public:
    explicit PushGateway(Receiver &receiver) : receiver_(receiver) {}
    ~PushGateway();
    Result Start();
    Result Prepare(const Config &config);
    void SetRoutes(std::vector<std::shared_ptr<const SubscriptionConfig>> routes);
    bool Ready() const { return ready_generation_.load() == generation_.load(); }

  private:
    void Run();

    Receiver &receiver_;
    PushAuth auth_;
    SnsAuth sns_auth_;
    std::mutex routes_mutex_;
    std::vector<std::shared_ptr<const SubscriptionConfig>> routes_;
    std::atomic<u64> generation_{1};
    std::atomic<u64> ready_generation_{0};
    Thread thread_{};
    bool started_ = false;
    std::atomic<bool> stopping_{false};
};

} // namespace messaging
