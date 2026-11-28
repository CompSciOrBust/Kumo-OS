#include <cloud_metadata/client.hpp>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <initializer_list>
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

void log(const char *s) {
    svcOutputDebugString(s, std::strlen(s));
}

int main() {
    using namespace cloud_metadata;
    Service service{};
    Result rc = 0;
    int failures = 0;
    for (int i = 0; i < 120; ++i) {
        rc = client::Connect(service);
        if (R_SUCCEEDED(rc))
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[cloud_test] FAIL connect\n");
        return 1;
    }
    Protocol protocol{};
    if (R_FAILED(client::GetProtocol(service, protocol)) || protocol.major != 1) {
        log("[cloud_test] FAIL protocol\n");
        ++failures;
    }
    ProviderReply provider{};
    for (int i = 0; i < 100; ++i) {
        rc = client::GetProvider(service, provider);
        if (R_SUCCEEDED(rc) && provider.detection == u32(Detection::Detected))
            break;
        svcSleepThread(250000000);
    }
    if (R_FAILED(rc)) {
        log("[cloud_test] FAIL detect\n");
        ++failures;
    }
    if (provider.provider == u32(Provider::Gcp) && provider.detection == u32(Detection::Detected)) {
        log("[cloud_test] PROVIDER GCP\n");
        char buf[8192]{};
        Output out{};

        struct Check {
            Field field;
            const char *expected;
        };

        for (const auto &item : {Check{Field::InstanceId, "123456789"}, Check{Field::InstanceName, "test-vm"},
                                 Check{Field::PrivateIpv4, "10.1.2.3"}}) {
            rc = client::GetField(service, item.field, buf, sizeof(buf), out);
            if (R_FAILED(rc) || out.status || std::string_view(buf, out.bytes_written) != item.expected) {
                log("[cloud_test] FAIL field\n");
                ++failures;
            }
        }
        rc = client::GetField(service, Field::Zone, buf, sizeof(buf), out);
        if (R_FAILED(rc) || out.status || std::string_view(buf, out.bytes_written) != "europe-west2-a") {
            log("[cloud_test] FAIL zone\n");
            ++failures;
        }
        rc = client::GetField(service, Field::Region, buf, sizeof(buf), out);
        if (R_FAILED(rc) || out.status || std::string_view(buf, out.bytes_written) != "europe-west2") {
            log("[cloud_test] FAIL region\n");
            ++failures;
        }
        rc = client::GetGcpAccessToken(service, buf, 1, out);
        if (R_FAILED(rc) || out.status != 1 || out.required_bytes != 10 || out.bytes_written) {
            log("[cloud_test] FAIL small\n");
            ++failures;
        }
        rc = client::GetGcpAccessToken(service, buf, sizeof(buf), out);
        if (R_FAILED(rc) || out.status || std::string_view(buf, out.bytes_written) != "test-token" ||
            out.extra < 1) {
            log("[cloud_test] FAIL token\n");
            ++failures;
        }
    } else if (provider.provider == u32(Provider::Aws) && provider.detection == u32(Detection::Detected)) {
        log("[cloud_test] PROVIDER AWS\n");
        char b[32]{};
        Output out{};
        rc = client::GetGcpAccessToken(service, b, sizeof(b), out);
        if (R_SUCCEEDED(rc)) {
            log("[cloud_test] FAIL aws token\n");
            ++failures;
        }
    } else if (provider.provider == u32(Provider::Other) &&
               provider.detection == u32(Detection::Inconclusive)) {
        log("[cloud_test] PROVIDER OTHER\n");
        char b[32]{};
        Output out{};
        rc = client::GetGcpAccessToken(service, b, sizeof(b), out);
        if (R_SUCCEEDED(rc)) {
            log("[cloud_test] FAIL other token\n");
            ++failures;
        }
    } else {
        log("[cloud_test] FAIL detect state\n");
        ++failures;
    }
    serviceClose(&service);
    if (failures)
        log("[cloud_test] COMPLETE failures=1\n");
    else
        log("[cloud_test] COMPLETE failures=0\n");
    return failures ? 1 : 0;
}
