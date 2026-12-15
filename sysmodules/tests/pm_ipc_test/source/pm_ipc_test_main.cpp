#include "../../../pm/source/memory_budget.hpp"

#include <cstddef>
#include <switch.h>
#include <algorithm>
#include <cstdio>

namespace {

constexpr u64 TestProgram = 0x0100000000001000;
constexpr Result ProcessNotFound = MAKERESULT(15, 1);
constexpr Result HookInUse = MAKERESULT(15, 4);
constexpr u64 Timeout = 8'000'000'000ULL;

bool Check(bool passed, const char *name, Result result = 0) {
    char line[192];
    const int length = std::snprintf(line, sizeof(line), "[pm_ipc_test] %s: %s (0x%x)\n",
                                     passed ? "PASS" : "FAIL", name, result);
    svcOutputDebugString(line, std::min(static_cast<size_t>(length), sizeof(line) - 1));
    return passed;
}

bool CheckResult(const char *name, Result result, Result expected = 0) {
    return Check(result == expected, name, result);
}

bool CheckBoot() {
    PmBootMode mode{};
    bool ok = Check(R_SUCCEEDED(pmbmGetBootMode(&mode)) && mode == PmBootMode_Normal, "normal boot mode");
    ok &= CheckResult("set maintenance boot", pmbmSetMaintenanceBoot());
    ok &= Check(R_SUCCEEDED(pmbmGetBootMode(&mode)) && mode == PmBootMode_Maintenance, "maintenance boot mode");

    auto *boot_mode = pmbmGetServiceSession();
    const u32 setting = 3;
    const u32 invalid_setting = 4;
    u32 returned = 0;
    ok &= CheckResult("set boot setting", serviceDispatchIn(boot_mode, 3, setting));
    ok &= CheckResult("reject invalid boot setting", serviceDispatchIn(boot_mode, 3, invalid_setting), MAKERESULT(15, 7));
    ok &= Check(R_SUCCEEDED(serviceDispatchOut(boot_mode, 2, returned)) && returned == setting, "read boot setting");

    Handle handle = INVALID_HANDLE;
    Result rc = serviceDispatch(pmshellGetServiceSession(), 9,
                                .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
                                .out_handles = &handle);
    ok &= CheckResult("get boot finished event", rc);
    if (R_SUCCEEDED(rc)) {
        Event event{};
        eventLoadRemote(&event, handle, false);
        ok &= CheckResult("boot event initially unsignaled", eventWait(&event, 0), KERNELRESULT(TimedOut));
        ok &= CheckResult("notify boot finished", pmshellNotifyBootFinished());
        ok &= CheckResult("boot event signaled", eventWait(&event, Timeout));
        ok &= CheckResult("repeated boot notification", pmshellNotifyBootFinished());
        eventClose(&event);
    }
    return ok;
}

bool CheckResourceLimits() {
    PmResourceLimitValues usage{}, peak{};
    bool ok = CheckResult("applet resource usage", pminfoGetAppletCurrentResourceLimitValues(&usage));
    ok &= CheckResult("applet resource peak", pminfoGetAppletPeakResourceLimitValues(&peak));
    ok &= Check(peak.physical_memory >= usage.physical_memory && peak.thread_count >= usage.thread_count,
                "applet peak covers current usage");
    const Result boost = pmshellBoostSystemMemoryResourceLimit(0x1000);
    if constexpr (pm::SharedApplicationMemoryPercent == 0)
        ok &= CheckResult("reject boost without an application memory budget", boost, KERNELRESULT(InvalidSize));
    else
        ok &= CheckResult("boost system memory", boost);
    ok &= CheckResult("restore system memory limit", pmshellBoostSystemMemoryResourceLimit(0));
    ok &= CheckResult("boost application threads", pmshellBoostApplicationThreadResourceLimit());
    ok &= CheckResult("boost system threads", pmshellBoostSystemThreadResourceLimit());
    return ok;
}

bool CheckHooks() {
    bool ok = true;
    u64 pids[4]{};
    u32 count = 1;
    u64 pid = 0;
    ok &= Check(R_SUCCEEDED(pmdmntGetJitDebugProcessIdList(&count, pids, 4)) && count == 0, "empty exception list");
    ok &= CheckResult("shell application PID absent", pmshellGetApplicationProcessIdForShell(&pid), ProcessNotFound);
    ok &= CheckResult("debug application PID absent", pmdmntGetApplicationProcessId(&pid), ProcessNotFound);
    ok &= CheckResult("terminate missing PID", pmshellTerminateProcess(0), ProcessNotFound);
    ok &= CheckResult("terminate missing program", pmshellTerminateProgram(0), ProcessNotFound);

    Event application_hook{};
    Event duplicate{};
    if (!CheckResult("arm application hook", pmdmntHookToCreateApplicationProcess(&application_hook)))
        return false;
    ok &= CheckResult("reject second application hook", pmdmntHookToCreateApplicationProcess(&duplicate), HookInUse);
    ok &= CheckResult("clear application hook", pmdmntClearHook(BIT(1)));
    eventClose(&application_hook);

    Event program_hook{};
    Event process_event{};
    if (!CheckResult("get process event", pmshellGetProcessEventHandle(&process_event)))
        return false;
    if (!CheckResult("arm program hook", pmdmntHookToCreateProcess(&program_hook, TestProgram)))
        return false;
    ok &= CheckResult("reject second program hook", pmdmntHookToCreateProcess(&duplicate, TestProgram), HookInUse);

    const NcmProgramLocation location{TestProgram, NcmStorageId_BuiltInSystem, {}};
    if (!CheckResult("launch hooked program", pmshellLaunchProgram(PmLaunchFlag_SignalOnExit, &location, &pid)))
        return false;
    ok &= CheckResult("program hook signaled", eventWait(&program_hook, Timeout));
    u64 lookup = 0;
    ok &= Check(R_SUCCEEDED(pmdmntGetProcessId(&lookup, TestProgram)) && lookup == pid, "debug process ID lookup");
    ok &= Check(R_SUCCEEDED(pmshellGetProcessId(&lookup, TestProgram)) && lookup == pid, "shell process ID lookup");
    ok &= Check(R_SUCCEEDED(pmdmntGetProgramId(&lookup, pid)) && lookup == TestProgram, "debug program ID lookup");
    ok &= Check(R_SUCCEEDED(pminfoGetProgramId(&lookup, pid)) && lookup == TestProgram, "info program ID lookup");
    ok &= CheckResult("start hooked program", pmdmntStartProcess(pid));
    ok &= CheckResult("process event signaled", eventWait(&process_event, Timeout));
    PmProcessEventInfo info{};
    ok &= Check(R_SUCCEEDED(pmshellGetProcessEventInfo(&info)) && info.event == PmProcessEvent_Exit &&
                info.process_id == pid, "hooked program exited");
    eventClose(&program_hook);
    eventClose(&process_event);
    ok &= CheckResult("clear program hook", pmdmntClearHook(BIT(0)));
    return ok;
}

bool CheckApplications() {
    constexpr u64 Application = 0x0100000000001F01;
    const NcmProgramLocation location{Application, NcmStorageId_BuiltInSystem, {}};
    if constexpr (pm::SharedApplicationMemoryPercent == 0) {
        u64 pid = 0;
        const Result rc = pmshellLaunchProgram(0, &location, &pid);
        return CheckResult("application launch exceeds zero memory budget", rc, KERNELRESULT(OutOfResource));
    }
    Event hook{};
    Event events{};
    if (!CheckResult("hook next application", pmdmntHookToCreateApplicationProcess(&hook)) ||
        !CheckResult("get application process events", pmshellGetProcessEventHandle(&events)))
        return false;

    bool ok = true;
    for (bool by_program : {false, true}) {
        u64 pid = 0;
        if (!CheckResult("launch application", pmshellLaunchProgram(PmLaunchFlag_SignalOnExit, &location, &pid)))
            return false;
        if (!by_program) {
            ok &= CheckResult("application hook signaled", eventWait(&hook, Timeout));
            u64 extra = 0;
            ok &= CheckResult("reject concurrent application",
                              pmshellLaunchProgram(0, &location, &extra), MAKERESULT(15, 5));
            ok &= CheckResult("start hooked application", pmdmntStartProcess(pid));
        }

        u64 lookup = 0;
        ok &= Check(R_SUCCEEDED(pmdmntGetApplicationProcessId(&lookup)) && lookup == pid, "debug application lookup");
        ok &= Check(R_SUCCEEDED(pmshellGetApplicationProcessIdForShell(&lookup)) && lookup == pid,
                    "shell application lookup");
        const Result terminated = by_program ? pmshellTerminateProgram(Application) : pmshellTerminateProcess(pid);
        ok &= CheckResult(by_program ? "terminate by program ID" : "terminate by PID", terminated);
        if (!CheckResult("application exit signaled", eventWait(&events, Timeout)))
            return false;
        PmProcessEventInfo info{};
        ok &= Check(R_SUCCEEDED(pmshellGetProcessEventInfo(&info)) && info.event == PmProcessEvent_Exit &&
                    info.process_id == pid, "application exit event");
    }
    eventClose(&events);
    eventClose(&hook);
    return ok;
}

bool CheckApplet() {
    const NcmProgramLocation location{0x0100000000001F03, NcmStorageId_BuiltInSystem, {}};
    if constexpr (pm::SharedAppletMemoryPercent == 0) {
        u64 pid = 0;
        const Result rc = pmshellLaunchProgram(0, &location, &pid);
        return CheckResult("applet launch exceeds zero memory budget", rc, KERNELRESULT(OutOfResource));
    }
    Event events{};
    u64 pid = 0;
    if (!CheckResult("get applet process events", pmshellGetProcessEventHandle(&events)) ||
        !CheckResult("launch applet", pmshellLaunchProgram(PmLaunchFlag_SignalOnExit, &location, &pid)))
        return false;

    PmResourceLimitValues usage{}, peak{};
    bool ok = Check(R_SUCCEEDED(pminfoGetAppletCurrentResourceLimitValues(&usage)) &&
                    usage.physical_memory != 0 && usage.thread_count != 0, "running applet has resource usage");
    ok &= CheckResult("terminate applet", pmshellTerminateProcess(pid));
    if (!CheckResult("applet exit signaled", eventWait(&events, Timeout)))
        return false;
    PmProcessEventInfo info{};
    ok &= Check(R_SUCCEEDED(pmshellGetProcessEventInfo(&info)) && info.event == PmProcessEvent_Exit &&
                info.process_id == pid, "applet exit event");
    ok &= Check(R_SUCCEEDED(pminfoGetAppletCurrentResourceLimitValues(&usage)) && usage.thread_count == 0,
                "applet thread usage released");
    ok &= Check(R_SUCCEEDED(pminfoGetAppletPeakResourceLimitValues(&peak)) && peak.thread_count != 0 &&
                peak.physical_memory != 0, "applet peak retained after exit");
    eventClose(&events);
    return ok;
}

bool CheckProcessCapacity() {
    // The bundled loader can pin 64 programs for either PM.
    constexpr size_t Capacity = 64;
    const NcmProgramLocation location{TestProgram, NcmStorageId_BuiltInSystem, {}};
    Event events{};
    if (!CheckResult("get capacity test process events", pmshellGetProcessEventHandle(&events)))
        return false;

    u64 pids[Capacity]{};
    for (size_t i = 0; i < Capacity; ++i) {
        const Result rc = pmshellLaunchProgram(PmLaunchFlag_StartSuspended | PmLaunchFlag_SignalOnExit,
                                               &location, &pids[i]);
        if (R_FAILED(rc)) {
            char message[96];
            std::snprintf(message, sizeof(message), "allocate process slot %zu of %zu", i + 1, Capacity);
            return CheckResult(message, rc);
        }
    }
    u64 overflow = 0;
    const Result overflow_result = pmshellLaunchProgram(PmLaunchFlag_StartSuspended, &location, &overflow);
    const bool ok = Check(R_FAILED(overflow_result), "loader rejects a 65th pinned program", overflow_result);
    for (u64 pid : pids) {
        const Result rc = pmdmntStartProcess(pid);
        if (R_FAILED(rc))
            return CheckResult("start process during capacity cleanup", rc);
        if (R_FAILED(eventWait(&events, Timeout)))
            return Check(false, "wait for process exit during capacity cleanup");
        PmProcessEventInfo info{};
        if (R_FAILED(pmshellGetProcessEventInfo(&info)) || info.event != PmProcessEvent_Exit ||
            info.process_id != pid)
            return Check(false, "reap process during capacity cleanup");
    }
    eventClose(&events);
    return Check(ok, "64 concurrent loader pins and exit monitoring");
}

bool CheckCrash() {
    constexpr u64 CrashProgram = TestProgram;
    const NcmProgramLocation location{CrashProgram, NcmStorageId_BuiltInSystem, {}};
    if (!CheckResult("open loader argument service", ldrShellInitialize()))
        return false;
    const char arguments[] = "hello_program\0--pm-test-crash";
    if (!CheckResult("set crash fixture arguments", ldrShellSetProgramArguments(CrashProgram, arguments, sizeof(arguments))))
        return false;

    Event events{};
    if (!CheckResult("get crash process events", pmshellGetProcessEventHandle(&events)))
        return false;
    u64 pid = 0;
    const Result launch = pmshellLaunchProgram(PmLaunchFlag_SignalOnCrash | PmLaunchFlag_SignalOnExit, &location, &pid);
    ldrShellSetProgramArguments(CrashProgram, "", 0);
    ldrShellExit();
    if (!CheckResult("launch crash fixture", launch) ||
        !CheckResult("crash event signaled", eventWait(&events, Timeout)))
        return false;

    PmProcessEventInfo info{};
    bool ok = Check(R_SUCCEEDED(pmshellGetProcessEventInfo(&info)) && info.event == PmProcessEvent_Crash &&
                    info.process_id == pid, "crash event contains PID");
    u32 count = 0;
    u64 exception_pid = 0;
    ok &= Check(R_SUCCEEDED(pmdmntGetJitDebugProcessIdList(&count, &exception_pid, 1)) &&
                count == 1 && exception_pid == pid, "crashed process in exception list");
    ok &= CheckResult("terminate crashed process", pmshellTerminateProcess(pid));
    if (!CheckResult("crashed process exit signaled", eventWait(&events, Timeout)))
        return false;
    ok &= Check(R_SUCCEEDED(pmshellGetProcessEventInfo(&info)) && info.event == PmProcessEvent_Exit &&
                info.process_id == pid, "crashed process exit event");
    eventClose(&events);
    return ok;
}

}

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(16) static char heap[64 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    if (config.X[0] != 0 || !config.X[1] || R_FAILED(smInitialize()))
        svcBreak(BreakReason_Panic, 0, 0);
    hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));
}

void __appExit() { smExit(); }
void __libnx_exit(int) { for (;;) svcSleepThread(1'000'000'000); }
}

int main() {
    if (!CheckResult("open pm:bm", pmbmInitialize()) ||
        !CheckResult("open pm:shell", pmshellInitialize()) ||
        !CheckResult("open pm:info", pminfoInitialize()) ||
        !CheckResult("open pm:dmnt", pmdmntInitialize()))
        return 1;

    bool ok = CheckBoot();
    ok &= CheckResourceLimits();
    ok &= CheckHooks();
    ok &= CheckApplications();
    ok &= CheckApplet();
    ok &= CheckCrash();
    ok &= CheckProcessCapacity();
    return Check(ok, "all stock command checks") ? 0 : 1;
}
