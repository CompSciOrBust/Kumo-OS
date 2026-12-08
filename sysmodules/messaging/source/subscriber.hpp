#pragma once

#include "config.hpp"
#include "provider.hpp"

#include <kumo/ipc/object.hpp>
#include <kumo/mutex.hpp>

#include <array>
#include <memory>
#include <list>

namespace messaging {

class Subscription;

class Receiver {
  public:
    ~Receiver();
    struct Update;
    Result Start();
    Result Prepare(const Config &config, Update &update);
    void Apply(Update &update);
    std::vector<std::shared_ptr<const SubscriptionConfig>> PushRoutes();

    bool OfferPush(const SubscriptionConfig &config, u64 sequence, u64 deadline_ns, Delivery delivery);
    unsigned NextPushResponse(const SubscriptionConfig &config);
    void FinishPush(const SubscriptionConfig &config, Status status);
    Result Open(std::string_view alias, kumo::ipc::ObjectRef &out);

  private:
    friend class Subscription;
    struct Completion {
        Status status = Status::Pending;
        Event *signal = nullptr;
    };
    struct Inbox {
        ~Inbox() { if (eventActive(&ready)) eventClose(&ready); }
        std::shared_ptr<const SubscriptionConfig> config;
        bool active = true;
        Event ready{};
        Delivery delivery;
        std::size_t consumers = 0;
        u64 owner = 0;
        u64 push_sequence = 0;
        u64 receipt = 0;
        u64 retry_at = 0;
        unsigned failures = 0;
        u64 renew_at = 0;
        u64 expires_at = 0;
        bool running = false;
        bool abandoned = false;
        Settlement settlement = Settlement::Nack;
        std::shared_ptr<Completion> completion;
        bool HasDelivery() const { return push_sequence || !delivery.ack_id.empty(); }
    };

  public:
    struct Update {
        std::list<std::unique_ptr<Inbox>> additions;
        std::vector<Inbox *> removed;
    };

  private:
    enum class Work { None, Pull, Settle, Extend };
    Inbox *Find(const SubscriptionConfig &config);
    void ClearDelivery(Inbox &inbox, Status status);
    Work NextWork(const Inbox &inbox, u64 now) const;
    void UpdateEvent(Inbox &inbox);
    void Run();
    void Reap();

    kumo::Mutex mutex_;
    CondVar changed_{};
    std::list<std::unique_ptr<Inbox>> inboxes_;
    std::array<Thread, 4> threads_{};
    std::size_t thread_count_ = 0;
    u64 next_id_ = 1;
    bool stopping_ = false;
};

} // namespace messaging
