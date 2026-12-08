#include "push_gateway.hpp"

#include "platform.hpp"
#include "gcp_pubsub.hpp"

#include <agw/client.hpp>
#include <algorithm>
#include <cstdio>

namespace messaging {
namespace {

constexpr u64 Second = 1'000'000'000;
constexpr u64 CheckInterval = Second / 50;
constexpr u64 CompletionMargin = Second / 4;
constexpr u64 MaxProcessingTime = 3 * Second;
constexpr std::size_t MaxBody = 64 * 1024;

struct PendingClaim {
    const SubscriptionConfig *config;
    u64 sequence;
    bool authenticating = false;
    u64 deadline = 0;
    SnsMessage sns{};
};

std::string_view GetBearer(const agw::sdk::Request &request) {
    std::string_view value;
    if (!agw::sdk::SingleHeader(request.Headers(), "authorization", value) ||
        value.size() <= 7 || !agw::sdk::HeaderNameEquals(value.substr(0, 7), "bearer "))
        return {};
    return value.substr(7);
}

unsigned Admit(PushAuth &auth, Receiver &receiver, const agw::sdk::Request &request,
               const SubscriptionConfig &config) {
    if (request.method != agw::Method::Post || request.path != config.push.path || request.streaming_body)
        return 400;
    // Routes are exposed on both gateway listeners. Only the TLS listener may
    // pass credentials and payload to the messaging service.
    constexpr u8 HttpsTransport = 2;
    if (request.transport != HttpsTransport)
        return 403;
    const auto token = GetBearer(request);
    if (token.empty())
        return 401;
    switch (auth.Verify(token, config.push)) {
    case Authentication::Invalid: return 403;
    case Authentication::Unavailable: return 503;
    case Authentication::Valid: break;
    }

    Delivery delivery;
    const std::string_view body(reinterpret_cast<const char *>(request.body.data()), request.body.size());
    if (!ReadPushMessage(body, config.subscription, delivery))
        return 400;

    const auto now = armTicksToNs(armGetSystemTick());
    const auto deadline = armTicksToNs(request.deadline);
    if (deadline <= now + CompletionMargin)
        return 503;
    return receiver.OfferPush(config, request.sequence,
                              std::min(deadline - CompletionMargin, now + MaxProcessingTime),
                              std::move(delivery)) ? 0 : 503;
}

unsigned ReadSnsRequest(const agw::sdk::Request &request, const SubscriptionConfig &config,
                        SnsMessage &message) {
    if (request.method != agw::Method::Post || request.path != config.push.path || request.streaming_body)
        return 400;
    if (request.transport != 2)
        return 403;
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800)
        return 503;
    const std::string_view body(reinterpret_cast<const char *>(request.body.data()), request.body.size());
    if (!ParseSnsMessage(body, config.subscription, wall, message))
        return 400;
    std::string_view type, topic, id;
    if (!agw::sdk::SingleHeader(request.Headers(), "x-amz-sns-message-type", type) ||
        !agw::sdk::SingleHeader(request.Headers(), "x-amz-sns-topic-arn", topic) ||
        !agw::sdk::SingleHeader(request.Headers(), "x-amz-sns-message-id", id) || topic != message.topic ||
        id != message.id ||
        type != (message.type == SnsType::Notification               ? "Notification"
                 : message.type == SnsType::SubscriptionConfirmation ? "SubscriptionConfirmation"
                                                                     : "UnsubscribeConfirmation"))
        return 400;
    return 0;
}

Result Complete(agw::sdk::Client &gateway, u64 sequence, unsigned status) {
    std::array<std::byte, 64> scratch{};
    constexpr agw::sdk::Header challenge{"WWW-Authenticate", "Bearer"};
    const auto headers = status == 401 ? std::span<const agw::sdk::Header>(&challenge, 1)
                                       : std::span<const agw::sdk::Header>{};
    return gateway.Complete(sequence, status, headers, {}, scratch);
}

} // namespace

Result PushGateway::Prepare(const Config &config) {
    if (!config.push_enabled)
        return 0;
    const auto has_route = [&](Provider provider) {
        return std::ranges::any_of(config.subscriptions, [&](const auto &entry) {
            return entry.mode == DeliveryMode::Push && entry.provider == provider;
        });
    };
    if (has_route(Provider::Gcp)) {
        if (const auto result = auth_.Start(); R_FAILED(result))
            return result;
    }
    if (has_route(Provider::AwsSns)) {
        if (const auto result = sns_auth_.Start(); R_FAILED(result))
            return result;
    }
    return 0;
}

void PushGateway::SetRoutes(std::vector<std::shared_ptr<const SubscriptionConfig>> routes) {
    std::scoped_lock lock(routes_mutex_);
    if (routes_ != routes) {
        routes_ = std::move(routes);
        ++generation_;
    }
}

Result PushGateway::Start() {
    const auto created = threadCreate(&thread_, [](void *context) {
        static_cast<PushGateway *>(context)->Run();
    }, this, nullptr, 64 * 1024, 44, -2);
    if (R_FAILED(created))
        return created;
    const auto result = threadStart(&thread_);
    if (R_FAILED(result))
        threadClose(&thread_);
    started_ = R_SUCCEEDED(result);
    return result;
}

PushGateway::~PushGateway() {
    if (started_) {
        stopping_ = true;
        threadWaitForExit(&thread_);
        threadClose(&thread_);
    }
}

void PushGateway::Run() {
    std::vector<std::byte> request_storage(MaxBody + 16 * 1024);
    u64 retry = Second / 4;
    u64 previous_generation = 0;
    Result last_registration = 0;
    while (!stopping_) {
        std::vector<std::shared_ptr<const SubscriptionConfig>> snapshot;
        u64 generation;
        {
            std::scoped_lock lock(routes_mutex_);
            snapshot = routes_;
            generation = generation_;
        }
        if (snapshot.empty()) {
            svcSleepThread(Second / 4);
            continue;
        }
        if (generation != previous_generation) {
            retry = Second / 4;
            previous_generation = generation;
        }
        std::vector<agw::sdk::Route> routes;
        for (const auto &route : snapshot)
            routes.push_back({static_cast<u32>(routes.size() + 1), agw::Method::Post, agw::sdk::RouteKind::Http,
                              route->push.path, MaxBody});
        agw::sdk::Client gateway;
        u16 major = 0, minor = 0;
        Result registration = agw::sdk::Unavailable;
        const char *stage = "service discovery";
        if (HasService("agw:ctl")) {
            stage = "service connection";
            registration = gateway.Connect();
            if (R_SUCCEEDED(registration)) {
                stage = "protocol negotiation";
                registration = gateway.GetProtocol(major, minor);
            }
            if (R_SUCCEEDED(registration)) {
                stage = "route registration";
                registration = major == 1 ? gateway.Register(routes) : agw::sdk::UnsupportedVersion;
            }
        }
        if (R_FAILED(registration)) {
            if (registration != last_registration) {
                char message[112];
                const auto bytes = std::snprintf(message, sizeof(message),
                                                 "[messaging] push %s failed (0x%x)\n", stage, registration);
                if (bytes > 0 && static_cast<std::size_t>(bytes) < sizeof(message))
                    svcOutputDebugString(message, bytes);
            }
            last_registration = registration;
            svcSleepThread(retry);
            retry = std::min<u64>(retry * 2, 4 * Second);
            continue;
        }

        last_registration = 0;
        retry = Second / 4;
        ready_generation_ = generation;
        constexpr std::string_view registered = "[messaging] push routes registered\n";
        svcOutputDebugString(registered.data(), registered.size());
        std::vector<PendingClaim> pending;
        pending.reserve(agw::MaxClaimsPerController);
        auto next_probe = armTicksToNs(armGetSystemTick()) + Second;
        while (!stopping_ && generation == generation_) {
            const auto now = armTicksToNs(armGetSystemTick());
            if (now >= next_probe) {
                if (R_FAILED(gateway.GetProtocol(major, minor)))
                    break;
                next_probe = now + Second;
            }
            bool connected = true;
            for (auto claim = pending.begin(); claim != pending.end();) {
                bool cancelled = false;
                const auto check = gateway.CheckClaim(claim->sequence, cancelled);
                if (R_FAILED(check) && check != agw::sdk::StaleRequest) {
                    connected = false;
                    break;
                }
                unsigned status = 0;
                if (check == agw::sdk::StaleRequest || cancelled) {
                    if (!claim->authenticating)
                        receiver_.FinishPush(*claim->config, Status::StaleReceipt);
                } else {
                    if (claim->authenticating) {
                        if (now >= claim->deadline)
                            status = 503;
                        else {
                            const auto verified = sns_auth_.Verify(claim->sns);
                            if (verified == Authentication::Invalid)
                                status = 403;
                            else if (verified == Authentication::Valid) {
                                if (claim->sns.type == SnsType::Notification) {
                                    if (receiver_.OfferPush(*claim->config, claim->sequence, claim->deadline,
                                                            std::move(claim->sns.delivery)))
                                        claim->authenticating = false;
                                    else
                                        status = 503;
                                } else if (claim->sns.type == SnsType::SubscriptionConfirmation) {
                                    const auto confirmed =
                                        sns_auth_.Confirm(claim->sns, claim->config->identity.get());
                                    if (confirmed == Status::Ok)
                                        status = 204;
                                    else if (confirmed != Status::Pending)
                                        status = 503;
                                } else {
                                    // An unsubscribe notice never silently resubscribes the endpoint.
                                    status = 204;
                                }
                            }
                        }
                    } else
                        status = receiver_.NextPushResponse(*claim->config);
                    if (!status) {
                        ++claim;
                        continue;
                    }
                    const auto result = Complete(gateway, claim->sequence, status);
                    if (!claim->authenticating)
                        receiver_.FinishPush(*claim->config,
                                             R_SUCCEEDED(result) ? Status::Ok : Status::OutcomeUnknown);
                    if (R_FAILED(result) && result != agw::sdk::StaleRequest) {
                        connected = false;
                        break;
                    }
                }
                claim = pending.erase(claim);
            }
            if (!connected)
                break;

            const auto waited = gateway.Wait(CheckInterval);
            if (waited == KERNELRESULT(TimedOut))
                continue;
            if (R_FAILED(waited))
                break;
            // Bound each claim burst so pending responses get a chance to settle.
            for (unsigned i = 0; i < 4; ++i) {
                agw::sdk::Request request{};
                const auto claimed = gateway.Claim(request_storage, request);
                if (claimed == agw::sdk::WouldBlock)
                    break;
                if (R_FAILED(claimed)) {
                    connected = false;
                    break;
                }

                const SubscriptionConfig *config = request.route_id && request.route_id <= snapshot.size()
                    ? snapshot[request.route_id - 1].get() : nullptr;
                unsigned status = 503;
                PendingClaim incoming{config, request.sequence};
                if (config && pending.size() < 8) {
                    if (config->provider == Provider::AwsSns) {
                        status = ReadSnsRequest(request, *config, incoming.sns);
                        const auto deadline = armTicksToNs(request.deadline);
                        if (!status && deadline <= now + CompletionMargin)
                            status = 503;
                        incoming.deadline =
                            std::min(deadline > CompletionMargin ? deadline - CompletionMargin : 0,
                                     now + MaxProcessingTime);
                        incoming.authenticating = true;
                    } else
                        status = Admit(auth_, receiver_, request, *config);
                }
                if (status) {
                    const auto result = Complete(gateway, request.sequence, status);
                    if (R_FAILED(result) && result != agw::sdk::StaleRequest) {
                        connected = false;
                        break;
                    }
                } else {
                    pending.push_back(std::move(incoming));
                }
            }
            if (!connected)
                break;
        }

        ready_generation_ = 0;
        gateway.Close();
        for (const auto &claim : pending)
            if (!claim.authenticating)
                receiver_.FinishPush(*claim.config, Status::OutcomeUnknown);
        if (!stopping_)
            svcSleepThread(retry);
    }
}

} // namespace messaging
