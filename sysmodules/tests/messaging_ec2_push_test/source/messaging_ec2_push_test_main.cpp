#include <kumo/messaging.h>
#include <string_view>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>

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
std::string last_message_id;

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
    for (unsigned i = 0; i < 2400; ++i) {
        const MessagingReceiveBuffers buffers{payload.data(), payload.size(), attributes.data(),
                                              attributes.size(), id.data(), id.size()};
        auto rc = messagingTryReceive(&subscription, &buffers, &result);
        if (R_FAILED(rc))
            return false;
        if (result.status == MessagingOk) {
            last_message_id.assign(id.data(), result.message_id_size);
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
    MessagingSubscription subscription{};
    Result rc = 1;
    for (unsigned i = 0; i < 160; ++i) {
        rc = messagingOpenSubscription("jobs", &subscription);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    Check(R_SUCCEEDED(rc), "connect push input");
    if (!failures) {
        constexpr char ready[] = "[messaging_test] READY push consumer\n";
        svcOutputDebugString(ready, sizeof(ready) - 1);
        std::string first_id, retry_id;
        for (unsigned i = 0; i < 3; ++i) {
            MessagingMessage delivery{};
            const bool received = Receive(subscription, delivery);
            Check(received, "receive signed SNS binary envelope");
            if (!received)
                break;
            if (i == 0)
                first_id = last_message_id;
            if (i == 1) {
                retry_id = last_message_id;
                Check(retry_id != first_id, "second published message has a new ID");
            }
            if (i == 2)
                Check(last_message_id == retry_id, "SNS retries the negatively acknowledged message");
            Check(Settle(subscription, delivery.receipt, i != 1), i == 1 ? "nack webhook" : "ack webhook");
        }
    }
    messagingCloseSubscription(&subscription);
    char line[100];
    std::snprintf(line, sizeof(line), "[messaging_test] COMPLETE failures=%u\n", failures);
    svcOutputDebugString(line, std::strlen(line));
    return failures ? 1 : 0;
}
