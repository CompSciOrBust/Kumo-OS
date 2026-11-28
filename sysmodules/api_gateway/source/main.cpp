#include "config/config.hpp"
#include "net/server.hpp"
#include "tls/server_tls.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <switch.h>

extern "C" {
#include <switch/services/bsd.h>
}

namespace {

void Log(const char* message) {
    svcOutputDebugString(message, std::strlen(message));
}

class SystemPartition {
public:
    bool Open() {
        if (R_FAILED(fsInitialize())) return false;
        initialized_ = true;
        FsFileSystem fs{};
        if (R_FAILED(fsOpenBisFileSystem(&fs, FsBisPartitionId_System, ""))) return false;
        mounted_ = fsdevMountDevice("system", fs) >= 0;
        return mounted_;
    }

    ~SystemPartition() {
        if (mounted_) fsdevUnmountDevice("system");
        if (initialized_) fsExit();
    }

private:
    bool initialized_{};
    bool mounted_{};
};

bool ResolveAddress(const agw::Config& config, std::uint32_t& address) {
    if (!config.http.primary && !config.https.primary) return true;
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) return false;
    const auto deadline = armGetSystemTick() + armNsToTicks(30'000'000'000ULL);
    bool available = false;
    do {
        if (R_SUCCEEDED(nifmGetCurrentIpAddress(&address)) && address != 0) {
            available = true;
            break;
        }
        svcSleepThread(250'000'000);
    } while (armGetSystemTick() < deadline);
    nifmExit();
    return available;
}

bool InitializeTls(const agw::Config& config, agw::tls::Context& tls) {
    if (!config.https.enabled) return true;
    std::array<char, 128> certificate{};
    std::array<char, 128> key{};
    std::snprintf(certificate.data(), certificate.size(), "system:/api_gateway/%s", config.certificate.value.data());
    std::snprintf(key.data(), key.size(), "system:/api_gateway/%s", config.private_key.value.data());
    return tls.Initialize(certificate.data(), key.data()) == 0;
}

}

extern "C" {

u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(0x1000) static char heap[2 * 1024 * 1024];
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    if (config.X[0] != 0 || config.X[1] == 0) svcExitProcess();
    hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
    if (R_FAILED(smInitialize())) svcExitProcess();
}

void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }

}

int main() {
    agw::Config config;
    agw::tls::Context tls;
    {
        SystemPartition system;
        if (!system.Open() || !agw::LoadConfig(config)) {
            Log("[api_gateway] could not load system:/api_gateway/config.json\n");
            return 1;
        }
        if (!InitializeTls(config, tls)) {
            Log("[api_gateway] could not initialize HTTPS certificate or key\n");
            return 1;
        }
    }

    std::uint64_t nonce{};
    if (R_FAILED(csrngInitialize())) {
        Log("[api_gateway] could not open csrng\n");
        return 1;
    }
    const auto random = csrngGetRandomBytes(&nonce, sizeof(nonce));
    csrngExit();
    if (R_FAILED(random)) return 1;

    std::uint32_t primary_address{};
    if (!ResolveAddress(config, primary_address)) {
        Log("[api_gateway] could not obtain an IPv4 address from nifm\n");
        return 1;
    }
    auto bsd_config = *bsdGetDefaultInitConfig();
    bsd_config.tcp_tx_buf_size = 0x8000;
    bsd_config.tcp_rx_buf_size = 0x8000;
    bsd_config.tcp_tx_buf_max_size = 0;
    bsd_config.tcp_rx_buf_max_size = 0;
    bsd_config.sb_efficiency = 1;
    if (R_FAILED(bsdInitialize(&bsd_config, 3, BIT(0)))) {
        Log("[api_gateway] could not initialize bsd:u\n");
        return 1;
    }
    const auto result = agw::net::Run(config, tls, primary_address, nonce);
    bsdExit();
    return result;
}
