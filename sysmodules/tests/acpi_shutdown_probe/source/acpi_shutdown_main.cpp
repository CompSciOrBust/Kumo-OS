#include <switch.h>
#include <cstdint>
#include <cstring>

extern "C" {
#include <switch/services/psc.h>
}

namespace {

constexpr size_t HeapSize = 256 * 1024;
constexpr u64 SmcGetConfig = 0xC3000002;
constexpr u64 ConfigItemSupportedHosVersion = 65011;
constexpr u32 HosVersionAtmosphereFlag = BIT(31);
constexpr unsigned HosVersionShift = 8;
constexpr s64 AcknowledgeDelayNs = 200'000'000;
constexpr s64 IdleSleepNs = 1'000'000'000;

void Log(const char *message) {
    svcOutputDebugString(message, std::strlen(message));
}

[[noreturn]] void SleepIndefinitely() {
    for (;;) {
        svcSleepThread(IdleSleepNs);
    }
}

} // namespace

extern "C" {

u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(16) static char heap[HeapSize];
    extern char *fake_heap_start;
    extern char *fake_heap_end;

    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    SecmonArgs config = {};
    config.X[0] = SmcGetConfig;
    config.X[1] = ConfigItemSupportedHosVersion;
    svcCallSecureMonitor(&config);

    if (config.X[0] == 0 && config.X[1] != 0) {
        const auto hos_version = static_cast<u32>(config.X[1] >> HosVersionShift);
        hosversionSet(HosVersionAtmosphereFlag | hos_version);
    }

    if (R_FAILED(smInitialize())) {
        __builtin_trap();
    }
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    SleepIndefinitely();
}

} // extern "C"

int main(int, char **) {
    if (R_FAILED(pscmInitialize())) {
        Log("[acpi_fixture] PSC connection failed\n");
        return 1;
    }

    PscPmModule module = {};
    if (R_FAILED(pscmGetPmModule(&module, PscPmModuleId_Fs, nullptr, 0, false))) {
        Log("[acpi_fixture] registration failed\n");
        return 1;
    }

    Log("[acpi_fixture] ready\n");
    if (R_FAILED(eventWait(&module.event, UINT64_MAX))) {
        Log("[acpi_fixture] wait failed\n");
        return 1;
    }

    PscPmState requested_state;
    u32 request_flags;
    if (R_FAILED(pscPmModuleGetRequest(&module, &requested_state, &request_flags))) {
        Log("[acpi_fixture] request read failed\n");
        return 1;
    }
    if (requested_state != PscPmState_ReadyShutdown) {
        Log("[acpi_fixture] unexpected request\n");
        return 1;
    }

    Log("[acpi_fixture] shutdown requested\n");

    // Delay the acknowledgement so the test can verify that PSC waits for it.
    svcSleepThread(AcknowledgeDelayNs);
    if (R_FAILED(pscPmModuleAcknowledge(&module, requested_state))) {
        Log("[acpi_fixture] acknowledge failed\n");
        return 1;
    }

    Log("[acpi_fixture] acknowledged\n");
    SleepIndefinitely();
}
