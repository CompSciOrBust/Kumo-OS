#include "process_manager.hpp"
#include "resource_limits.hpp"

#include <climits>
#include <cstring>

#include <array>
#include <deque>
#include <mutex>

#include <kumo/assert.hpp>

namespace pm {
namespace {

constexpr Result ProcessNotFound = MAKERESULT(15, 1);
constexpr Result AlreadyStarted = MAKERESULT(15, 2);
constexpr Result InvalidProgramInfo = MAKERESULT(15, 6);
constexpr Result ProcessTableFull = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
constexpr Result DebugHookInUse = MAKERESULT(15, 4);
constexpr Result ApplicationRunning = MAKERESULT(15, 5);

struct Process {
    Handle handle;
    u64 pid;
    u64 program_id;
    u64 pin;
    u32 flags;
    u32 stack_size;
    u8 priority;
    u8 core;
    bool started;
    ProcessGroup group;
    s64 state;
    bool crash_reported;
};

constexpr size_t ProcessCapacity = 96;
// Each monitor waits on its own wake event and at most 48 process handles.
constexpr size_t ProcessesPerMonitor = 48;
struct ProcessMonitor {
    Event wake;
    Thread thread;
};

std::mutex process_lock;
std::array<Process, ProcessCapacity> processes{};
std::array<ProcessMonitor, ProcessCapacity / ProcessesPerMonitor> monitors{};
std::deque<PmProcessEventInfo> events;
Event process_event{};
Event program_hook_event{};
Event application_hook_event{};
Event boot_finished_event{};
u64 hooked_program = 0;
bool hook_application = false;
bool boot_finished = false;

void Publish(PmProcessEvent kind, u64 pid) {
    events.push_back({kind, pid});
    KUMO_ABORT_RESULT(eventFire(&process_event));
}

void Monitor(void *context) {
    auto &monitor = *static_cast<ProcessMonitor *>(context);
    const size_t first = (&monitor - monitors.data()) * ProcessesPerMonitor;
    for (;;) {
        std::array<Handle, ProcessesPerMonitor + 1> handles{monitor.wake.revent};
        std::array<Process *, ProcessesPerMonitor + 1> entries{};
        s32 count = 1;
        {
            std::scoped_lock lock(process_lock);
            KUMO_ABORT_RESULT(eventClear(&monitor.wake));
            for (size_t i = first; i < first + ProcessesPerMonitor; ++i) {
                auto &process = processes[i];
                if (process.handle) {
                    handles[count] = process.handle;
                    entries[count++] = &process;
                }
            }
        }

        s32 index = 0;
        KUMO_ABORT_RESULT(svcWaitSynchronization(&index, handles.data(), count, UINT64_MAX));
        if (index == 0)
            continue;

        std::scoped_lock lock(process_lock);
        auto &process = *entries[index];
        // Reset before reading state so a later transition still wakes us.
        // The kernel rejects reset once a process has exited.
        const Result reset = svcResetSignal(process.handle);
        s64 state = 0;
        KUMO_ABORT_RESULT(svcGetProcessInfo(&state, process.handle, ProcessInfoType_ProcessState));
        if (state == ProcessState_Exited) {
            KUMO_ABORT_RESULT(smManagerTipcUnregisterProcess(process.pid));
            KUMO_ABORT_RESULT(fsprUnregisterProgram(process.pid));
            KUMO_ABORT_RESULT(ldrPmUnpinProgram(process.pin));
            svcCloseHandle(process.handle);
            if (process.flags & PmLaunchFlag_SignalOnExit)
                Publish(PmProcessEvent_Exit, process.pid);
            process = {};
            continue;
        }
        KUMO_ABORT_RESULT(reset);
        if (state != process.state) {
            // A debugger can attach and detach without resuming the crashed
            // process. Report another exception only after it runs again.
            if (state == ProcessState_Crashed && !process.crash_reported) {
                Publish(PmProcessEvent_Crash, process.pid);
                process.crash_reported = true;
            }
            if (state == ProcessState_Running || state == ProcessState_RunningAttached)
                process.crash_reported = false;
            if (process.flags & PmLaunchFlag_SignalOnDebug) {
                if (state == ProcessState_DebugSuspended)
                    Publish(PmProcessEvent_DebugBreak, process.pid);
                if (state == ProcessState_RunningAttached || state == ProcessState_Running)
                    Publish(PmProcessEvent_DebugStart, process.pid);
            }
            process.state = state;
        }
    }
}

Result RegisterInitialFileAccess() {
    u64 first = 0, last = 0;
    Result rc = svcGetSystemInfo(&first, SystemInfoType_InitialProcessIdRange,
                                 INVALID_HANDLE, InitialProcessIdRangeInfo_Minimum);
    if (R_FAILED(rc))
        return rc;
    rc = svcGetSystemInfo(&last, SystemInfoType_InitialProcessIdRange,
                          INVALID_HANDLE, InitialProcessIdRangeInfo_Maximum);
    if (R_FAILED(rc))
        return rc;

    // HorizonUEFI's FS registry associates initial KIPs with SYSTEM by PID.
    const std::array<u8, 0x1c> header{1};
    const std::array<u8, 0x2c> descriptor{1};
    std::array<u64, 128> pids{};
    s32 count = 0;
    rc = svcGetProcessList(&count, pids.data(), pids.size());
    if (R_FAILED(rc))
        return rc;
    if (count < 0 || static_cast<size_t>(count) > pids.size())
        return KERNELRESULT(OutOfResource);
    for (s32 i = 0; i < count; ++i) {
        const u64 pid = pids[i];
        if (pid < first || pid > last)
            continue;
        rc = fsprRegisterProgram(pid, pid, NcmStorageId_BuiltInSystem,
                                 header.data(), header.size(), descriptor.data(), descriptor.size(), 0);
        if (R_FAILED(rc))
            return rc;
    }
    return 0;
}

Result RegisterServicesForProcess(u64 pid, const LoaderProgramInfo &info) {
    const u8 *acid_sac = info.ac_buffer;
    const u8 *aci0_sac = acid_sac + info.acid_sac_size;
    return smManagerTipcRegisterProcess(pid, acid_sac, info.acid_sac_size, aci0_sac, info.aci0_sac_size);
}

Result RegisterFileAccess(u64 pid, const NcmProgramLocation &location, const LoaderProgramInfo &info) {
    const u8 *fac = info.ac_buffer + info.acid_sac_size + info.aci0_sac_size;
    const u8 *fah = fac + info.acid_fac_size;
    return fsprRegisterProgram(pid, location.program_id, static_cast<NcmStorageId>(location.storageID),
                              fah, info.aci0_fah_size, fac, info.acid_fac_size, 0);
}

}

Result InitializeProcesses() {
    SecmonArgs config{{0xC3000002, 65011}};
    svcCallSecureMonitor(&config);
    KUMO_ASSERT(config.X[0] == 0 && config.X[1] != 0);
    hosversionSet(BIT(31) | static_cast<u32>(config.X[1] >> 8));

    KUMO_ABORT_RESULT(fsprInitialize());
    KUMO_ABORT_RESULT(smManagerTipcInitialize());
    KUMO_ABORT_RESULT(RegisterInitialFileAccess());

    // The existing SM uses the first call to release boot deferrals and the
    // second to refresh its firmware version after those services are reachable.
    KUMO_ABORT_RESULT(tipcDispatch(smManagerTipcGetServiceSession(), 65000));
    KUMO_ABORT_RESULT(tipcDispatch(smManagerTipcGetServiceSession(), 65000));
    KUMO_ABORT_RESULT(ldrPmInitialize());

    KUMO_ABORT_RESULT(InitializeResourceLimits());
    KUMO_ABORT_RESULT(eventCreate(&program_hook_event, true));
    KUMO_ABORT_RESULT(eventCreate(&application_hook_event, true));
    KUMO_ABORT_RESULT(eventCreate(&boot_finished_event, false));
    KUMO_ABORT_RESULT(eventCreate(&process_event, true));
    for (auto &monitor : monitors) {
        KUMO_ABORT_RESULT(eventCreate(&monitor.wake, false));
        KUMO_ABORT_RESULT(threadCreate(&monitor.thread, Monitor, &monitor, nullptr, 0x8000, 44, -2));
        KUMO_ABORT_RESULT(threadStart(&monitor.thread));
    }
    return 0;
}

Result Launch(const NcmProgramLocation &location, u32 flags, u64 &pid) {
    std::scoped_lock lock(process_lock);
    Process *slot = nullptr;
    for (auto &process : processes) {
        if (!process.handle) {
            slot = &process;
            break;
        }
    }
    if (!slot)
        return ProcessTableFull;

    LoaderProgramInfo info{};
    const LoaderProgramAttributes attributes{};
    Result rc = ldrPmGetProgramInfo(&location, &attributes, &info);
    if (R_FAILED(rc))
        return rc;
    constexpr u16 ProcessTypeMask = 3;
    const auto group = static_cast<ProcessGroup>(info.application_type & ProcessTypeMask);
    const Handle limit = ResourceLimitFor(group);
    if (limit == INVALID_HANDLE)
        return InvalidProgramInfo;
    if (group == ProcessGroup::Application) {
        for (const auto &process : processes) {
            if (process.handle && process.group == ProcessGroup::Application)
                return ApplicationRunning;
        }
    }
    const u64 access_size = static_cast<u64>(info.acid_sac_size) + info.aci0_sac_size +
                            info.acid_fac_size + info.aci0_fah_size;
    if (access_size > sizeof(info.ac_buffer))
        return InvalidProgramInfo;

    NcmProgramLocation resolved = location;
    resolved.program_id = info.program_id;
    const bool program_hook = hooked_program != 0 && resolved.program_id == hooked_program;
    const bool app_hook = !program_hook && hook_application && group == ProcessGroup::Application;
    const bool suspended = program_hook || app_hook || (flags & PmLaunchFlag_StartSuspended);
    u64 pin = 0;
    rc = ldrPmPinProgram(&resolved, &pin);
    if (R_FAILED(rc))
        return rc;

    Handle handle = INVALID_HANDLE;
    bool fs_registered = false;
    bool sm_registered = false;
    const auto create = [&]() -> Result {
        constexpr u32 EnableJitDebug = BIT(0);
        constexpr u32 DisableAslr = BIT(1);
        const bool jit_debug = (flags & PmLaunchFlag_SignalOnCrash) || !(flags & PmLaunchFlag_StartSuspended);
        const u32 loader_flags = (jit_debug ? EnableJitDebug : 0) |
                                 ((flags & PmLaunchFlag_DisableAslr) ? DisableAslr : 0);
        Result result = ldrPmCreateProcess(pin, loader_flags, limit, &attributes, &handle);
        if (R_FAILED(result))
            return result;
        result = svcGetProcessId(&pid, handle);
        if (R_FAILED(result))
            return result;
        result = RegisterFileAccess(pid, resolved, info);
        if (R_FAILED(result))
            return result;
        fs_registered = true;
        result = RegisterServicesForProcess(pid, info);
        if (R_FAILED(result))
            return result;
        sm_registered = true;
        if (suspended)
            return 0;
        return svcStartProcess(handle, info.main_thread_priority, info.default_cpu_id, info.main_thread_stack_size);
    };

    rc = create();
    if (R_FAILED(rc)) {
        if (sm_registered)
            KUMO_ABORT_RESULT(smManagerTipcUnregisterProcess(pid));
        if (fs_registered)
            KUMO_ABORT_RESULT(fsprUnregisterProgram(pid));
        if (handle != INVALID_HANDLE)
            svcCloseHandle(handle);
        KUMO_ABORT_RESULT(ldrPmUnpinProgram(pin));
        return rc;
    }

    constexpr u16 AllowDebug = BIT(2);
    if (!(info.application_type & AllowDebug))
        flags &= ~(PmLaunchFlag_SignalOnStart | PmLaunchFlag_SignalOnDebug);
    const bool started = !suspended;
    *slot = {handle, pid, resolved.program_id, pin, flags, info.main_thread_stack_size,
             info.main_thread_priority, info.default_cpu_id, started, group,
             started ? ProcessState_Running : ProcessState_Created, false};
    if (program_hook) {
        hooked_program = 0;
        KUMO_ABORT_RESULT(eventFire(&program_hook_event));
    }
    if (app_hook) {
        hook_application = false;
        KUMO_ABORT_RESULT(eventFire(&application_hook_event));
    }
    const size_t monitor_index = (slot - processes.data()) / ProcessesPerMonitor;
    KUMO_ABORT_RESULT(eventFire(&monitors[monitor_index].wake));
    if (started && (flags & PmLaunchFlag_SignalOnStart))
        Publish(PmProcessEvent_Start, pid);
    return 0;
}

Result Start(u64 pid) {
    std::scoped_lock lock(process_lock);
    for (auto &process : processes) {
        if (!process.handle || process.pid != pid)
            continue;
        if (process.started)
            return AlreadyStarted;
        Result rc = svcStartProcess(process.handle, process.priority, process.core, process.stack_size);
        if (R_SUCCEEDED(rc)) {
            process.started = true;
            process.state = ProcessState_Running;
            if (process.flags & PmLaunchFlag_SignalOnStart)
                Publish(PmProcessEvent_Start, pid);
        }
        return rc;
    }
    return ProcessNotFound;
}

Result Terminate(u64 id, bool by_program) {
    std::scoped_lock lock(process_lock);
    for (const auto &process : processes) {
        if (process.handle && (by_program ? process.program_id : process.pid) == id)
            return svcTerminateProcess(process.handle);
    }
    return ProcessNotFound;
}

Result GetProcessId(u64 program_id, u64 &pid) {
    std::scoped_lock lock(process_lock);
    for (const auto &process : processes) {
        if (process.handle && process.program_id == program_id) {
            pid = process.pid;
            return 0;
        }
    }
    return ProcessNotFound;
}

Result GetProgramId(u64 pid, u64 &program_id) {
    std::scoped_lock lock(process_lock);
    for (const auto &process : processes) {
        if (process.handle && process.pid == pid) {
            program_id = process.program_id;
            return 0;
        }
    }
    return ProcessNotFound;
}

Result GetApplicationProcessId(u64 &pid) {
    std::scoped_lock lock(process_lock);
    for (const auto &process : processes) {
        if (process.handle && process.group == ProcessGroup::Application) {
            pid = process.pid;
            return 0;
        }
    }
    return ProcessNotFound;
}

Result GetExceptionProcesses(void *buffer, size_t bytes, u32 &count) {
    if (bytes > INT_MAX)
        return InvalidProgramInfo;
    std::scoped_lock lock(process_lock);
    count = 0;
    for (const auto &process : processes) {
        if (count == bytes / sizeof(u64))
            break;
        if (process.handle && process.state == ProcessState_Crashed) {
            std::memcpy(static_cast<u8 *>(buffer) + count * sizeof(u64), &process.pid, sizeof(u64));
            ++count;
        }
    }
    return 0;
}

Result HookProgram(u64 program, Handle &event) {
    if (program == 0)
        return KERNELRESULT(InvalidEnumValue);
    std::scoped_lock lock(process_lock);
    if (hooked_program)
        return DebugHookInUse;
    KUMO_ABORT_RESULT(svcClearEvent(program_hook_event.wevent));
    hooked_program = program;
    event = program_hook_event.revent;
    return 0;
}

Result HookApplication(Handle &event) {
    std::scoped_lock lock(process_lock);
    if (hook_application)
        return DebugHookInUse;
    KUMO_ABORT_RESULT(svcClearEvent(application_hook_event.wevent));
    hook_application = true;
    event = application_hook_event.revent;
    return 0;
}

void ClearHooks(u32 mask) {
    std::scoped_lock lock(process_lock);
    if (mask & BIT(0))
        hooked_program = 0;
    if (mask & BIT(1))
        hook_application = false;
}

Result NotifyBootFinished() {
    // HorizonUEFI starts its boot programs through the launcher KIP.
    if (boot_finished)
        return 0;
    const Result rc = eventFire(&boot_finished_event);
    if (R_SUCCEEDED(rc))
        boot_finished = true;
    return rc;
}

Handle GetBootFinishedEvent() {
    return boot_finished_event.revent;
}

Handle GetProcessEvent() {
    return process_event.revent;
}

PmProcessEventInfo TakeProcessEvent() {
    std::scoped_lock lock(process_lock);
    if (events.empty())
        return {};
    const auto event = events.front();
    events.pop_front();
    if (!events.empty())
        KUMO_ABORT_RESULT(eventFire(&process_event));
    return event;
}

}
