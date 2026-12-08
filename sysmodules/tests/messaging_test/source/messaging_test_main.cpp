#include <kumo/messaging.h>
#include <string_view>
#include <array>
#include <cstdio>
#include <cstring>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    if (R_FAILED(smInitialize()))
        svcExitProcess();
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    svcExitProcess();
}
}
unsigned failures = 0;

void Check(bool ok, const char *label) {
    char line[160];
    std::snprintf(line, sizeof(line), "[messaging_test] %s %s\n", ok ? "PASS" : "FAIL", label);
    svcOutputDebugString(line, std::strlen(line));
    if (!ok)
        ++failures;
}

bool Receive(MessagingSubscription &subscription, MessagingMessage &result) {
    static std::array<std::byte, MessagingMaxPayloadBytes> payload;
    static std::array<char, MessagingMaxAttributesBytes> attributes;
    static std::array<char, MessagingMaxMessageIdBytes> id;
    for (unsigned i = 0; i < 160; ++i) {
        const MessagingReceiveBuffers buffers{payload.data(), payload.size(), attributes.data(),
                                              attributes.size(), id.data(), id.size()};
        auto rc = messagingTryReceive(&subscription, &buffers, &result);
        if (R_FAILED(rc))
            return false;
        if (result.status == MessagingOk) {
            constexpr unsigned char expected[] = {0, 255, 'S', 'Q', 'S', 0, 128};
            // Serialization may normalize Unicode escaping; compare payload and attribute keys.
            std::string_view actual(attributes.data(), result.attributes_size);
            return result.payload_size == sizeof(expected) &&
                   !std::memcmp(payload.data(), expected, sizeof(expected)) && result.message_id_size &&
                   actual.find("live-aws") != actual.npos && actual.find("unicode") != actual.npos;
        }
        if (result.status != MessagingWouldBlock)
            return false;
        svcSleepThread(250000000);
    }
    return false;
}

bool Settle(MessagingSubscription &subscription, u64 receipt, bool ack) {
    MessagingStatus status{};
    auto rc = ack ? messagingAck(&subscription, receipt, &status) : messagingNack(&subscription, receipt, &status);
    if (R_FAILED(rc) || status != MessagingPending)
        return false;
    for (unsigned i = 0; i < 80; ++i) {
        rc = messagingGetSettlement(&subscription, receipt, &status);
        if (R_FAILED(rc))
            return false;
        if (status != MessagingPending)
            return status == MessagingOk;
        svcSleepThread(100000000);
    }
    return false;
}

int main() {
    MessagingPublisher publisher{};
    MessagingSubscription subscription{};
    Result rc = 1;
    for (unsigned i = 0; i < 160; ++i) {
        rc = messagingOpenPublisher("jobs", &publisher);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    Check(R_SUCCEEDED(rc), "open publisher");
    Check(R_SUCCEEDED(messagingOpenSubscription("jobs", &subscription)), "open subscription");
    if (!failures) {
        bool published = false;
        // Metadata detection and network-time synchronization finish after startup.
        for (unsigned attempt = 0; attempt < 120 && !published; ++attempt) {
            constexpr unsigned char bytes[] = {0, 255, 'S', 'Q', 'S', 0, 128};
            MessagingPublishResult result{};
            std::array<char, MessagingMaxMessageIdBytes> id{};
            rc = messagingPublishAndWait(&publisher, bytes, sizeof(bytes),
                                        R"({"event":"live-aws","unicode":"☃"})",
                                        id.data(), id.size(), 20'000'000'000, &result);
            published = R_SUCCEEDED(rc) && result.status == MessagingOk && result.message_id_size;
            if (!published) {
                char line[128];
                std::snprintf(line, sizeof(line), "[messaging_test] readiness rc=%x result=%u\n",
                              rc, static_cast<u32>(result.status));
                svcOutputDebugString(line, std::strlen(line));
                if (result.status != MessagingUnavailable)
                    break;
                svcSleepThread(500000000);
            }
        }
        Check(published, "publish binary payload and attributes");
        if (published) {
            MessagingMessage first{};
            const bool received = Receive(subscription, first);
            Check(received, "receive binary payload and attributes");
            if (received) {
                // Hold beyond the initial 15-second visibility period to exercise renewal.
                svcSleepThread(18000000000LL);
                Check(Settle(subscription, first.receipt, false), "nack after visibility renewal");
                MessagingMessage second{};
                const bool redelivered = Receive(subscription, second);
                Check(redelivered && second.receipt != first.receipt, "redelivery with fresh local receipt");
                if (redelivered)
                    Check(Settle(subscription, second.receipt, true), "ack deletes delivery");
                MessagingStatus stale{};
                Check(R_SUCCEEDED(messagingAck(&subscription, first.receipt, &stale)) &&
                          stale == MessagingStaleReceipt,
                      "reject stale local receipt");
            }
        }
    }
    messagingCloseSubscription(&subscription);
    messagingClosePublisher(&publisher);
    char line[100];
    std::snprintf(line, sizeof(line), "[messaging_test] COMPLETE failures=%u\n", failures);
    svcOutputDebugString(line, std::strlen(line));
    return failures ? 1 : 0;
}
