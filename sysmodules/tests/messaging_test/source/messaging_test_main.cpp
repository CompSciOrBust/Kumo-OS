#include <messaging/client.hpp>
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
using namespace messaging;
unsigned failures = 0;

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
    for (unsigned i = 0; i < 160; ++i) {
        auto rc = client::TryReceive(subscription, payload, attributes, id, result);
        if (R_FAILED(rc))
            return false;
        if (result.status == static_cast<u32>(Status::Ok)) {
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
    Service output{}, input{}, publisher{}, subscription{};
    Result rc = 1;
    for (unsigned i = 0; i < 160; ++i) {
        rc = client::ConnectOutput(output);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    Check(R_SUCCEEDED(rc), "connect output");
    Check(R_SUCCEEDED(client::ConnectInput(input)), "connect input");
    if (!failures) {
        Check(R_SUCCEEDED(client::OpenPublisher(output, "jobs", publisher)), "open publisher");
        Check(R_SUCCEEDED(client::OpenSubscription(input, "jobs", subscription)), "open subscription");
    }
    if (!failures) {
        bool published = false;
        // Metadata detection and network-time synchronization finish after startup.
        for (unsigned attempt = 0; attempt < 120 && !published; ++attempt) {
            Service operation{};
            if (R_FAILED(client::CreatePublishOperation(publisher, operation)))
                break;
            constexpr unsigned char bytes[] = {0, 255, 'S', 'Q', 'S', 0, 128};
            Status status{};
            rc = client::BeginPublish(operation, {reinterpret_cast<const std::byte *>(bytes), sizeof(bytes)},
                                      R"({"event":"live-aws","unicode":"\u2603"})", status);
            OperationResult result{};
            std::array<char, MaxMessageIdBytes> id{};
            if (R_SUCCEEDED(rc) && status == Status::Ok) {
                for (unsigned i = 0; i < 200; ++i) {
                    rc = client::GetPublishResult(operation, id, result);
                    if (R_FAILED(rc) || result.status != static_cast<u32>(Status::Pending))
                        break;
                    svcSleepThread(100000000);
                }
                published = R_SUCCEEDED(rc) && result.status == static_cast<u32>(Status::Ok) &&
                            result.message_id_bytes;
            }
            serviceClose(&operation);
            if (!published) {
                char line[128];
                std::snprintf(line, sizeof(line), "[messaging_test] readiness rc=%x status=%u result=%u\n",
                              rc, static_cast<u32>(status), result.status);
                svcOutputDebugString(line, std::strlen(line));
                if (result.status != static_cast<u32>(Status::Unavailable))
                    break;
                svcSleepThread(500000000);
            }
        }
        Check(published, "publish binary payload and attributes");
        if (published) {
            ReceiveResult first{};
            const bool received = Receive(subscription, first);
            Check(received, "receive binary payload and attributes");
            if (received) {
                // Hold beyond the initial 15-second visibility period to exercise renewal.
                svcSleepThread(18000000000LL);
                Check(Settle(subscription, first.receipt, false), "nack after visibility renewal");
                ReceiveResult second{};
                const bool redelivered = Receive(subscription, second);
                Check(redelivered && second.receipt != first.receipt, "redelivery with fresh local receipt");
                if (redelivered)
                    Check(Settle(subscription, second.receipt, true), "ack deletes delivery");
                Status stale{};
                Check(R_SUCCEEDED(client::Ack(subscription, first.receipt, stale)) &&
                          stale == Status::StaleReceipt,
                      "reject stale local receipt");
            }
        }
    }
    for (auto *service : {&subscription, &publisher, &input, &output})
        serviceClose(service);
    char line[100];
    std::snprintf(line, sizeof(line), "[messaging_test] COMPLETE failures=%u\n", failures);
    svcOutputDebugString(line, std::strlen(line));
    return failures ? 1 : 0;
}
