#include <messaging/client.hpp>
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
using namespace messaging;
unsigned failures = 0;
std::string last_message_id;

void Check(bool ok, const char *label) {
    char line[160];
    std::snprintf(line, sizeof(line), "[messaging_test] %s %s\n", ok ? "PASS" : "FAIL", label);
    svcOutputDebugString(line, std::strlen(line));
    if (!ok)
        ++failures;
}

bool Receive(Service &subscription, ReceiveResult &result) {
    static std::array<std::byte, MaxPayloadBytes> payload;
    static std::array<char, MaxAttributesBytes> attributes;
    static std::array<char, MaxMessageIdBytes> id;
    for (unsigned i = 0; i < 2400; ++i) {
        auto rc = client::TryReceive(subscription, payload, attributes, id, result);
        if (R_FAILED(rc))
            return false;
        if (result.status == static_cast<u32>(Status::Ok)) {
            last_message_id.assign(id.data(), result.message_id_bytes);
            constexpr unsigned char expected[] = {0, 255, 'S', 'Q', 'S', 0, 128};
            // Serialization may normalize Unicode escaping; compare payload and attribute keys.
            std::string_view actual(attributes.data(), result.attributes_bytes);
            return result.payload_bytes == sizeof(expected) &&
                   !std::memcmp(payload.data(), expected, sizeof(expected)) && result.message_id_bytes &&
                   actual.find("live-aws") != actual.npos && actual.find("unicode") != actual.npos;
        }
        if (result.status != static_cast<u32>(Status::WouldBlock))
            return false;
        svcSleepThread(250000000);
    }
    return false;
}

bool Settle(Service &subscription, u64 receipt, bool ack) {
    Status status{};
    auto rc = ack ? client::Ack(subscription, receipt, status) : client::Nack(subscription, receipt, status);
    if (R_FAILED(rc) || status != Status::Pending)
        return false;
    for (unsigned i = 0; i < 80; ++i) {
        rc = client::GetSettlement(subscription, receipt, status);
        if (R_FAILED(rc))
            return false;
        if (status != Status::Pending)
            return status == Status::Ok;
        svcSleepThread(100000000);
    }
    return false;
}

int main() {
    Service root{}, subscription{};
    Result rc = 1;
    for (unsigned i = 0; i < 160; ++i) {
        rc = client::ConnectInput(root);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    Check(R_SUCCEEDED(rc), "connect push input");
    if (!failures)
        Check(R_SUCCEEDED(client::OpenSubscription(root, "jobs", subscription)), "open push subscription");
    if (!failures) {
        constexpr char ready[] = "[messaging_test] READY push consumer\n";
        svcOutputDebugString(ready, sizeof(ready) - 1);
        std::string first_id, retry_id;
        for (unsigned i = 0; i < 3; ++i) {
            ReceiveResult delivery{};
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
    serviceClose(&subscription);
    serviceClose(&root);
    char line[100];
    std::snprintf(line, sizeof(line), "[messaging_test] COMPLETE failures=%u\n", failures);
    svcOutputDebugString(line, std::strlen(line));
    return failures ? 1 : 0;
}
