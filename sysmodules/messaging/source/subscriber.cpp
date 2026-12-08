#include "subscriber.hpp"

#include <kumo/ipc/dispatch.hpp>

#include <algorithm>
#include <cstring>
#include <mutex>

namespace messaging {
using namespace kumo::ipc;

namespace {
constexpr CommandOptions Mapped{.buffers = BufferMode::Mapped, .normal_map_alias = true};
constexpr u64 Second = 1'000'000'000;
constexpr u64 LeaseBudget = 60 * Second;
constexpr u64 RenewalInterval = 4 * Second;

u64 Now() { return armTicksToNs(armGetSystemTick()); }

Result Failure(Error error) { return MAKERESULT(ResultModule, static_cast<u32>(error)); }

void Copy(std::string_view value, OutBuffer output) {
    if (!value.empty())
        std::memcpy(output.GetPointer(), value.data(), value.size());
}
} // namespace

class Subscription final : public ServiceObject {
  public:
    Subscription(Receiver &worker, Receiver::Inbox &inbox)
        : worker_(worker), inbox_(inbox), id_(worker.next_id_++) {
        ++inbox_.consumers;
    }

    ~Subscription() override {
        std::scoped_lock lock(worker_.mutex_);
        --inbox_.consumers;
        if (last_completion_)
            last_completion_->signal = nullptr;
        if (eventActive(&settled_))
            eventClose(&settled_);
        if (inbox_.owner == id_ && !inbox_.completion)
            inbox_.abandoned = true;
        if (!inbox_.consumers && !inbox_.completion)
            inbox_.abandoned = true;
        worker_.UpdateEvent(inbox_);
        condvarWakeAll(&worker_.changed_);
    }

    Result CreateEvent() { return eventCreate(&settled_, false); }

    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<Subscription, NoData, NoData, 0, 0,
                        [](Subscription &self, const NoData &, NoData &, Arguments<0, 0> &args) -> Result {
                            args.ReturnCopy({self.inbox_.ready.revent});
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::GetReadableEvent)),
            MakeCommand<Subscription, NoData, ReceiveResult, 0, 3,
                        [](Subscription &self, const NoData &, ReceiveResult &out, Arguments<0, 3> &args) -> Result {
                            self.Receive(out, args.Out(0), args.Out(1), args.Out(2));
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::TryReceive), Mapped),
            MakeCommand<Subscription, u64, u32, 0, 0,
                        [](Subscription &self, u64 receipt, u32 &out, Arguments<0, 0> &) -> Result {
                            out = static_cast<u32>(self.Settle(receipt, Settlement::Ack));
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::Ack)),
            MakeCommand<Subscription, u64, u32, 0, 0,
                        [](Subscription &self, u64 receipt, u32 &out, Arguments<0, 0> &) -> Result {
                            out = static_cast<u32>(self.Settle(receipt, Settlement::Nack));
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::Nack)),
            MakeCommand<Subscription, u64, u32, 0, 0,
                        [](Subscription &self, u64 receipt, u32 &out, Arguments<0, 0> &) -> Result {
                            std::scoped_lock lock(self.worker_.mutex_);
                            out = static_cast<u32>(self.last_receipt_ == receipt && self.last_completion_
                                                       ? self.last_completion_->status : Status::StaleReceipt);
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::GetSettlement)),
            MakeCommand<Subscription, u64, NoData, 0, 0,
                        [](Subscription &self, u64 receipt, NoData &, Arguments<0, 0> &args) -> Result {
                            std::scoped_lock lock(self.worker_.mutex_);
                            if (self.last_receipt_ != receipt || !self.last_completion_)
                                return Failure(Error::NotFound);
                            args.ReturnCopy({self.settled_.revent});
                            return 0;
                        }>(static_cast<u32>(SubscriptionCommand::GetSettlementEvent)),
        });
        return commands.Dispatch(this, request, reply);
    }

  private:
    void Receive(ReceiveResult &out, OutBuffer payload, OutBuffer attributes, OutBuffer id) {
        std::scoped_lock lock(worker_.mutex_);
        out = {};
        out.status = static_cast<u32>(Status::WouldBlock);
        if (!inbox_.HasDelivery() || inbox_.owner || inbox_.abandoned || Now() >= inbox_.expires_at)
            return;

        const auto &delivery = inbox_.delivery;
        out.payload_bytes = delivery.payload.size();
        out.attributes_bytes = delivery.attributes.size();
        out.message_id_bytes = delivery.message_id.size();
        const auto fits = [](std::string_view value, OutBuffer buffer) {
            return value.empty() || (buffer.GetPointer() && buffer.GetSize() >= value.size());
        };
        if (!fits(delivery.payload, payload) || !fits(delivery.attributes, attributes) || !fits(delivery.message_id, id)) {
            out.status = static_cast<u32>(Status::BufferTooSmall);
            return;
        }

        Copy(delivery.payload, payload);
        Copy(delivery.attributes, attributes);
        Copy(delivery.message_id, id);
        inbox_.owner = id_;
        out.receipt = inbox_.receipt;
        out.status = static_cast<u32>(Status::Ok);
        worker_.UpdateEvent(inbox_);
    }

    Status Settle(u64 receipt, Settlement action) {
        std::scoped_lock lock(worker_.mutex_);
        if (last_receipt_ == receipt && last_completion_)
            return last_completion_->status;
        if (inbox_.abandoned || inbox_.owner != id_ || inbox_.receipt != receipt || Now() >= inbox_.expires_at)
            return Status::StaleReceipt;

        last_completion_ = std::make_shared<Receiver::Completion>();
        eventClear(&settled_);
        last_completion_->signal = &settled_;
        last_receipt_ = receipt;
        inbox_.completion = last_completion_;
        inbox_.settlement = action;
        condvarWakeAll(&worker_.changed_);
        return Status::Pending;
    }

    Receiver &worker_;
    Receiver::Inbox &inbox_;
    u64 id_;
    u64 last_receipt_ = 0;
    Event settled_{};
    std::shared_ptr<Receiver::Completion> last_completion_;
};

Receiver::~Receiver() {
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeAll(&changed_);
    }
    for (std::size_t i = 0; i < thread_count_; ++i) {
        threadWaitForExit(&threads_[i]);
        threadClose(&threads_[i]);
    }
}

Result Receiver::Prepare(const Config &config, Update &update) {
    std::scoped_lock lock(mutex_);
    for (const auto &entry : config.subscriptions) {
        if (entry.mode == DeliveryMode::Push && !config.push_enabled)
            continue;
        const auto same_alias = [&](const auto &inbox) {
            return inbox->active && inbox->config->alias == entry.alias;
        };
        if (std::ranges::any_of(inboxes_, same_alias))
            continue;
        auto inbox = std::make_unique<Inbox>();
        inbox->config = std::make_shared<SubscriptionConfig>(entry);
        if (const Result result = eventCreate(&inbox->ready, false); R_FAILED(result))
            return result;
        update.additions.push_back(std::move(inbox));
    }
    for (auto &inbox : inboxes_) {
        if (inbox->active && std::ranges::none_of(config.subscriptions, [&](const auto &entry) {
                return entry.alias == inbox->config->alias;
            }))
            update.removed.push_back(inbox.get());
    }
    return 0;
}

void Receiver::Apply(Update &update) {
    std::scoped_lock lock(mutex_);
    for (auto *inbox : update.removed)
        inbox->active = false;
    inboxes_.splice(inboxes_.end(), update.additions);
    Reap();
    condvarWakeAll(&changed_);
}

std::vector<std::shared_ptr<const SubscriptionConfig>> Receiver::PushRoutes() {
    std::scoped_lock lock(mutex_);
    std::vector<std::shared_ptr<const SubscriptionConfig>> routes;
    for (const auto &inbox : inboxes_)
        if (inbox->active && inbox->config->mode == DeliveryMode::Push)
            routes.push_back(inbox->config);
    return routes;
}

void Receiver::Reap() {
    inboxes_.remove_if([](const auto &inbox) {
        return !inbox->active && !inbox->consumers && !inbox->running && !inbox->HasDelivery();
    });
}

Result Receiver::Start() {
    const auto count = threads_.size();
    for (; thread_count_ < count; ++thread_count_) {
        auto &thread = threads_[thread_count_];
        const Result created = threadCreate(&thread, [](void *arg) {
            static_cast<Receiver *>(arg)->Run();
        }, this, nullptr, 64 * 1024, 44, -2);
        if (R_FAILED(created))
            return created;
        if (const Result started = threadStart(&thread); R_FAILED(started)) {
            threadClose(&thread);
            return started;
        }
    }
    return 0;
}

Receiver::Inbox *Receiver::Find(const SubscriptionConfig &config) {
    const auto match = std::ranges::find_if(inboxes_, [&](const auto &inbox) { return inbox->config.get() == &config; });
    return match == inboxes_.end() ? nullptr : match->get();
}

Result Receiver::Open(std::string_view alias, ObjectRef &out) {
    std::unique_lock lock(mutex_);
    const auto match = std::ranges::find_if(inboxes_, [&](const auto &inbox) {
        return inbox->active && inbox->config->alias == alias;
    });
    if (match == inboxes_.end())
        return Failure(Error::Unavailable);
    auto *inbox = match->get();
    auto *subscription = new (std::nothrow) Subscription(*this, *inbox);
    if (!subscription)
        return Failure(Error::Busy);
    auto object = ObjectRef::Adopt(subscription);
    const auto result = subscription->CreateEvent();
    if (R_SUCCEEDED(result)) {
        out = std::move(object);
        condvarWakeAll(&changed_);
    }
    lock.unlock();
    return result;
}

bool Receiver::OfferPush(const SubscriptionConfig &config, u64 sequence, u64 deadline_ns, Delivery delivery) {
    std::scoped_lock lock(mutex_);
    auto *inbox = Find(config);
    if (!inbox || !inbox->active || inbox->HasDelivery() || !inbox->consumers || deadline_ns <= Now())
        return false;
    inbox->delivery = std::move(delivery);
    inbox->push_sequence = sequence;
    inbox->receipt = next_id_++;
    inbox->expires_at = deadline_ns;
    inbox->abandoned = false;
    UpdateEvent(*inbox);
    return true;
}

unsigned Receiver::NextPushResponse(const SubscriptionConfig &config) {
    std::scoped_lock lock(mutex_);
    auto *inbox = Find(config);
    if (!inbox || !inbox->push_sequence)
        return 503;
    if (inbox->completion)
        return inbox->settlement == Settlement::Ack ? 204 : 503;
    if (!inbox->abandoned && Now() < inbox->expires_at)
        return 0;
    inbox->abandoned = true;
    UpdateEvent(*inbox);
    return 503;
}

void Receiver::FinishPush(const SubscriptionConfig &config, Status status) {
    std::scoped_lock lock(mutex_);
    auto *inbox = Find(config);
    if (inbox && inbox->push_sequence)
        ClearDelivery(*inbox, status);
}

void Receiver::ClearDelivery(Inbox &inbox, Status status) {
    if (inbox.completion) {
        inbox.completion->status = status;
        if (inbox.completion->signal)
            eventFire(inbox.completion->signal);
    }
    inbox.completion.reset();
    inbox.delivery = {};
    inbox.owner = 0;
    inbox.receipt = 0;
    inbox.push_sequence = 0;
    inbox.abandoned = false;
    UpdateEvent(inbox);
}

Receiver::Work Receiver::NextWork(const Inbox &inbox, u64 now) const {
    if (inbox.running || inbox.config->mode != DeliveryMode::Pull)
        return Work::None;
    if (inbox.delivery.ack_id.empty())
        return inbox.consumers && now >= inbox.retry_at ? Work::Pull : Work::None;
    if (inbox.completion || inbox.abandoned || now >= inbox.expires_at)
        return Work::Settle;
    return now >= inbox.renew_at ? Work::Extend : Work::None;
}

void Receiver::UpdateEvent(Inbox &inbox) {
    if (inbox.HasDelivery() && !inbox.owner && !inbox.abandoned)
        eventFire(&inbox.ready);
    else
        eventClear(&inbox.ready);
}

void Receiver::Run() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        Reap();
        Inbox *inbox = nullptr;
        Work work = Work::None;
        const auto now = Now();
        // Settle and renew outstanding deliveries before starting another long poll.
        for (const bool allow_pull : {false, true}) {
            for (auto it = inboxes_.begin(); it != inboxes_.end(); ++it) {
                const auto next = NextWork(**it, now);
                if (next == Work::None || (next == Work::Pull) != allow_pull)
                    continue;
                inbox = it->get();
                work = next;
                inboxes_.splice(inboxes_.end(), inboxes_, it);
                break;
            }
            if (inbox)
                break;
        }
        if (!inbox) {
            condvarWaitTimeout(&changed_, mutex_.native_handle(), Second / 4);
            continue;
        }

        inbox->running = true;
        if (work == Work::Settle && !inbox->completion) {
            inbox->abandoned = true;
            UpdateEvent(*inbox);
        }
        const auto action = work == Work::Extend ? Settlement::Extend
                            : inbox->completion ? inbox->settlement : Settlement::Nack;
        const auto &adapter = GetAdapter(inbox->config->provider);
        const auto resource = std::string_view(inbox->config->subscription);
        const auto *identity = inbox->config->identity.get();
        const auto receipt = std::string_view(inbox->delivery.ack_id);
        Delivery delivery;
        lock.unlock();
        auto status = work == Work::Pull ? adapter.pull(identity, resource, delivery)
                                         : adapter.settle(identity, resource, receipt, action);
        if (work == Work::Pull && status == Status::Ok)
            status = adapter.settle(identity, resource, delivery.ack_id, Settlement::Extend);
        lock.lock();

        inbox->running = false;
        const auto completed = Now();
        if (work == Work::Pull) {
            if (status == Status::Ok || status == Status::Pending)
                inbox->failures = 0;
            else
                inbox->failures = std::min(inbox->failures + 1, 5u);
            const auto retry_delay = (Second / 2) << inbox->failures;
            inbox->retry_at = completed + retry_delay;
            if (status == Status::Ok) {
                inbox->delivery = std::move(delivery);
                inbox->receipt = next_id_++;
                inbox->renew_at = completed + RenewalInterval;
                inbox->expires_at = completed + LeaseBudget;
                inbox->abandoned = !inbox->consumers;
            }
        } else if (work == Work::Extend) {
            inbox->renew_at = completed + RenewalInterval;
            if (status != Status::Ok && !inbox->completion)
                inbox->abandoned = true;
        } else {
            ClearDelivery(*inbox, status);
        }
        UpdateEvent(*inbox);
    }
}

} // namespace messaging
