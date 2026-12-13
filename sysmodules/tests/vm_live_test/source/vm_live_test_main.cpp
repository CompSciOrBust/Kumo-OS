#include <kumo/vm.hpp>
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

void __appInit() { if (R_FAILED(smInitialize())) svcExitProcess(); }
void __appExit() { smExit(); }
void __libnx_exit(int) { svcExitProcess(); }
}

namespace {

constexpr char Alias[] = "live-test";
constexpr u64 OperationTimeout = 115'000'000'000;
std::array<unsigned char, VmMaxSerialBytes> serial;
VmUsageHistory usage;

void Log(const char *step, Result rc, u32 status, u32 http) {
    char line[160];
    std::snprintf(line, sizeof(line), "[vm_live_test] %s rc=0x%x status=%u http=%u\n", step, rc, status, http);
    svcOutputDebugString(line, std::strlen(line));
}

bool ReadSerial(const VmSerialOptions &options, VmOperationResult &out) {
    kumo::vm::Operation operation;
    VmStatus status = VmPending;
    auto rc = operation.Open(Alias);
    if (R_SUCCEEDED(rc))
        rc = operation.BeginSerial(options, status);
    if (R_FAILED(rc) || status != VmOk) {
        Log("serial submission failed", rc, status, 0);
        return false;
    }

    rc = operation.Wait(OperationTimeout, out);
    if (R_SUCCEEDED(rc) && out.status == VmBufferTooSmall && out.serial_size &&
        out.serial_size <= serial.size()) {
        const auto first = out;
        rc = operation.GetResult(out, serial.data(), first.serial_size);
        if (out.serial_size != first.serial_size || out.serial_flags != first.serial_flags ||
            out.serial_start != first.serial_start || out.serial_next != first.serial_next ||
            std::memcmp(out.serial_timestamp, first.serial_timestamp, sizeof(out.serial_timestamp))) {
            Log("serial result changed when read again", rc, out.status, out.http_status);
            return false;
        }
    }
    Log("serial", rc, out.status, out.http_status);
    return R_SUCCEEDED(rc) && out.status == VmOk && out.http_status == 200 &&
           out.serial_size <= serial.size();
}

bool CheckSerial() {
    VmOperationResult first{};
    if (!ReadSerial({}, first))
        return false;
    if (!(first.serial_flags & VmSerialHasOffsets))
        return true;
    VmOperationResult next{};
    const auto rc = kumo::vm::GetSerialOutputByAlias(Alias, {.port = 1, .offset = first.serial_next},
                                                      serial.data(), serial.size(), next);
    Log("serial", rc, next.status, next.http_status);
    return first.serial_start >= 0 && first.serial_next >= first.serial_start &&
           R_SUCCEEDED(rc) && next.status == VmOk && next.http_status == 200 &&
           (next.serial_flags & VmSerialHasOffsets) && next.serial_start >= first.serial_next &&
           next.serial_next >= next.serial_start;
}

void LogUsage(const char *step, Result rc, u32 flags) {
    u32 samples = 0;
    const auto total = R_SUCCEEDED(rc) && usage.sample_count <= VmMaxUsageSamples ? usage.sample_count : 0;
    for (u32 i = 0; i < total; ++i)
        if ((usage.samples[i].available & flags) == flags)
            ++samples;
    char line[160];
    std::snprintf(line, sizeof(line), "[vm_live_test] %s rc=0x%x samples=%u/%u\n",
                  step, rc, samples, total);
    svcOutputDebugString(line, std::strlen(line));
}

bool CheckUsage() {
    const auto cpu = vmGetCpuUsageByAlias(Alias, nullptr, &usage);
    if (cpu == VM_RESULT_FROM_STATUS(VmAccessDenied))
        return true; // Monitoring is opt-in. The runner requires these checks with --usage.

    const auto valid = [](Result result, u32 flags) {
        if (R_FAILED(result) || usage.sample_count != 12 ||
            usage.window.bucket_seconds != VmDefaultUsageBucketSeconds ||
            usage.window.end_time - usage.window.start_time != 3600)
            return false;
        for (u32 i = 0; i < usage.sample_count; ++i)
            if (usage.samples[i].available & ~flags)
                return false;
        return true;
    };
    const bool cpu_ok = valid(cpu, VmUsageHasCpu);
    LogUsage(cpu_ok ? "cpu usage matches" : "cpu usage failed", cpu, VmUsageHasCpu);

    const auto network = vmGetNetworkUsageByAlias(Alias, nullptr, &usage);
    const bool network_ok = valid(network, VmUsageHasReceived | VmUsageHasSent);
    LogUsage(network_ok ? "network usage matches" : "network usage failed", network,
             VmUsageHasReceived | VmUsageHasSent);
    return cpu_ok && network_ok;
}

bool CheckInfo() {
    VmInfo info{};
    const auto rc = vmGetInfoByAlias(Alias, &info);
    const bool pass = R_SUCCEEDED(rc) && info.instance_id[0] && info.architecture[0] && info.machine_type[0];
    Log(pass ? "info matches" : "info failed", rc, 0, 0);
    return pass;
}

bool CheckState(VmState expected) {
    VmState state = VmStateUnknown;
    const auto rc = kumo::vm::GetStateByAlias(Alias, state);
    const bool matches = R_SUCCEEDED(rc) && state == expected;
    Log(matches ? "state matches" : "state mismatch", rc, state, 0);
    return matches;
}

bool CheckRestart(Result (*restart)(const char *), const char *label) {
    const auto rc = restart(Alias);
    if (rc == VM_RESULT_FROM_STATUS(VmAccessDenied))
        return true; // This action is opt-in and provider-specific.
    Log(label, rc, 0, 0);
    return R_SUCCEEDED(rc);
}

bool WaitForNetworkTime() {
    const auto rc = timeInitialize();
    if (R_FAILED(rc)) {
        Log("time initialization failed", rc, 0, 0);
        return false;
    }
    const auto deadline = armTicksToNs(armGetSystemTick()) + 30'000'000'000;
    do {
        u64 now = 0;
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_NetworkSystemClock, &now)) && now >= 1577836800) {
            timeExit();
            return true;
        }
        svcSleepThread(250'000'000);
    } while (armTicksToNs(armGetSystemTick()) < deadline);
    timeExit();
    Log("network time unavailable", 0, 0, 0);
    return false;
}

bool CheckRuntimeConfig(bool persistent) {
    constexpr char alias[] = "config-test";
    constexpr char credential[] = "config-test-role";
    constexpr char fragment[] = R"({
        "credentials": {"config-test-role": {"type": "ec2_instance"}},
        "instances": {"config-test": {"provider": "aws", "region": "us-east-1",
            "instance_id": "i-0123456789abcdef0", "actions": ["state"], "credential": "config-test-role"}}
    })";
    constexpr char conflict[] = R"({
        "instances": {"config-test": {"provider": "aws", "region": "us-east-1",
            "instance_id": "i-0123456789abcdef0", "actions": ["stop"], "credential": "config-test-role"}}
    })";

    auto rc = vmConfigAdd(fragment, sizeof(fragment) - 1, persistent);
    if (R_FAILED(rc)) {
        Log("config add failed", rc, 0, 0);
        return false;
    }

    kumo::vm::Operation retained;
    const bool opened = R_SUCCEEDED(retained.Open(alias));
    const bool repeated = R_SUCCEEDED(vmConfigAdd(fragment, sizeof(fragment) - 1, persistent));
    const bool rejected = vmConfigAdd(conflict, sizeof(conflict) - 1, persistent) ==
                          VM_RESULT_FROM_STATUS(VmAlreadyExists);
    const bool in_use = vmConfigRemoveCredential(credential, persistent) ==
                        VM_RESULT_FROM_STATUS(VmCredentialInUse);
    VmInfo info{};
    const bool info_denied = vmGetInfoByAlias(alias, &info) == VM_RESULT_FROM_STATUS(VmAccessDenied);
    const bool usage_denied = vmGetCpuUsageByAlias(alias, nullptr, &usage) == VM_RESULT_FROM_STATUS(VmAccessDenied) &&
        vmGetNetworkUsageByAlias(alias, nullptr, &usage) == VM_RESULT_FROM_STATUS(VmAccessDenied);
    const auto removed = vmConfigRemoveInstance(alias, persistent);
    const auto removed_credential = vmConfigRemoveCredential(credential, persistent);
    kumo::vm::Operation missing;
    const bool hidden = missing.Open(alias) == VM_RESULT_FROM_STATUS(VmNotFound);
    VmStatus status = VmPending;
    const bool retained_target = opened && R_SUCCEEDED(retained.Begin(VmStop, status)) && status == VmAccessDenied;
    const bool pass = repeated && rejected && in_use && info_denied && usage_denied && R_SUCCEEDED(removed) &&
                      R_SUCCEEDED(removed_credential) && hidden && retained_target;
    Log(pass ? "config passed" : "config failed", removed, status, removed_credential);
    return pass;
}

bool Run() {
    VmProtocol protocol{};
    const auto protocol_result = vmGetProtocol(&protocol);
    if (R_FAILED(protocol_result) || protocol.major != 1 || protocol.minor < 2 || (protocol.actions & 0x1ff) != 0x1ff ||
        protocol.max_serial_bytes < serial.size()) {
        Log("protocol check failed", protocol_result, 0, 0);
        return false;
    }

    if (!CheckRuntimeConfig(false) || !CheckRuntimeConfig(true) || !WaitForNetworkTime() || !CheckUsage() || !CheckInfo())
        return false;

    const auto start = kumo::vm::StartByAlias(Alias);
    if (start == VM_RESULT_FROM_STATUS(VmAccessDenied)) {
        Log("serial-only", start, 0, 0);
        return CheckSerial();
    }
    Log("start", start, 0, 0);
    const bool checks_ok = R_SUCCEEDED(start) && CheckState(VmStateRunning) && CheckSerial() &&
                           CheckRestart(kumo::vm::RebootByAlias, "reboot") &&
                           CheckRestart(kumo::vm::ResetByAlias, "reset");

    // Run the stop even when the start wait or serial check failed.
    const auto stop = kumo::vm::StopByAlias(Alias);
    Log("stop", stop, 0, 0);
    const bool stopped_ok = R_SUCCEEDED(stop) && CheckState(VmStateStopped);
    return checks_ok && stopped_ok;
}

} // namespace

int main() {
    const bool pass = Run();
    const char *message = pass ? "[vm_live_test] PASS\n" : "[vm_live_test] FAIL\n";
    svcOutputDebugString(message, std::strlen(message));
    return pass ? 0 : 1;
}
