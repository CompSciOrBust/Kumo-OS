#include "sns_auth.hpp"
#include "aws_sns.hpp"
#include "provider_support.hpp"
#include <algorithm>
#include <mutex>

namespace messaging {
namespace {
constexpr u64 Second = 1'000'000'000;

u64 Now() {
    return armTicksToNs(armGetSystemTick());
}
} // namespace

Result SnsAuth::Start() {
    if (started_)
        return 0;
    if (const auto result = InitializeMessagingCrypto(); R_FAILED(result))
        return result;
    const auto created = threadCreate(
        &thread_, [](void *context) { static_cast<SnsAuth *>(context)->Run(); }, this, nullptr, 64 * 1024, 44,
        -2);
    if (R_FAILED(created))
        return created;
    const auto result = threadStart(&thread_);
    if (R_FAILED(result))
        threadClose(&thread_);
    started_ = R_SUCCEEDED(result);
    return result;
}

SnsAuth::~SnsAuth() {
    if (!started_)
        return;
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
        condvarWakeOne(&changed_);
    }
    threadWaitForExit(&thread_);
    threadClose(&thread_);
}

Authentication SnsAuth::Verify(const SnsMessage &message) {
    std::string pem;
    {
        std::scoped_lock lock(mutex_);
        const auto now = Now();
        auto item = std::ranges::find(certificates_, message.certificate_url, &Certificate::url);
        if (item == certificates_.end()) {
            std::erase_if(certificates_,
                          [&](const auto &c) { return !c.running && c.expires && c.expires <= now; });
            if (certificates_.size() >= 16)
                return Authentication::Unavailable;
            certificates_.push_back({message.certificate_url});
            condvarWakeOne(&changed_);
            return Authentication::Unavailable;
        }
        if (!item->expires || item->expires <= now) {
            condvarWakeOne(&changed_);
            return Authentication::Unavailable;
        }
        if (item->pem.empty())
            return Authentication::Unavailable;
        pem = item->pem;
    }
    u64 wall = 0;
    if (R_FAILED(timeGetCurrentTime(TimeType_NetworkSystemClock, &wall)) || wall < 1577836800)
        return Authentication::Unavailable;
    return VerifySnsSignature(message, pem, wall) ? Authentication::Valid : Authentication::Invalid;
}

Status SnsAuth::Confirm(const SnsMessage &message, const RequestCredential *identity) {
    std::scoped_lock lock(mutex_);
    const auto now = Now();
    std::erase_if(confirmations_, [&](const auto &c) { return !c.running && c.expires <= now; });
    auto item = std::ranges::find_if(confirmations_, [&](const auto &c) {
        return c.topic == message.topic && c.token == message.token && c.identity == identity;
    });
    if (item != confirmations_.end())
        return item->status;
    if (confirmations_.size() >= 16)
        return Status::Busy;
    confirmations_.push_back(
        {message.topic, message.token, identity, Status::Pending, 0, now + 3600 * Second});
    condvarWakeOne(&changed_);
    return Status::Pending;
}

void SnsAuth::Run() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        const auto now = Now();
        auto certificate = std::ranges::find_if(
            certificates_, [&](const auto &c) { return !c.running && c.expires <= now; });
        if (certificate != certificates_.end()) {
            const auto url = certificate->url;
            certificate->running = true;
            lock.unlock();
            auto reply = detail::Perform(url, nullptr, nullptr, 2);
            const bool ok = reply.transport == Status::Ok && reply.status == 200 && !reply.body.empty() &&
                            reply.body.size() <= 16384;
            lock.lock();
            certificate = std::ranges::find(certificates_, url, &Certificate::url);
            certificate->pem = ok ? std::move(reply.body) : std::string{};
            certificate->expires = Now() + (ok ? 3600 : 30) * Second;
            certificate->running = false;
            continue;
        }
        auto confirmation = std::ranges::find_if(confirmations_, [&](const auto &c) {
            return !c.running && c.status != Status::Ok && c.retry_at <= now && c.expires > now;
        });
        if (confirmation != confirmations_.end()) {
            const auto topic = confirmation->topic, token = confirmation->token;
            const auto *identity = confirmation->identity;
            confirmation->running = true;
            lock.unlock();
            const auto status = ConfirmSnsSubscription(identity, topic, token);
            lock.lock();
            confirmation = std::ranges::find_if(confirmations_, [&](const auto &c) {
                return c.topic == topic && c.token == token && c.identity == identity;
            });
            confirmation->status = status;
            confirmation->retry_at = Now() + 5 * Second;
            confirmation->running = false;
            continue;
        }
        condvarWaitTimeout(&changed_, mutex_.native_handle(), Second);
    }
}
} // namespace messaging
