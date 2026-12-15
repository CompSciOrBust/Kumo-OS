#include "process_manager.hpp"
#include "resource_limits.hpp"

#include <kumo/assert.hpp>
#include <kumo/ipc/dispatch.hpp>
#include <kumo/ipc/object_server.hpp>

extern "C" {
u32 __nx_applet_type = AppletType_None;

void __libnx_initheap() {
    alignas(16) static char heap[1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = heap;
    fake_heap_end = heap + sizeof(heap);
}

void __appInit() {
    KUMO_ABORT_RESULT(smInitialize());
}

void __appExit() {
    smExit();
}

void __libnx_exit(int) {
    KUMO_ABORT("PM exited");
}
}

namespace {

using namespace kumo::ipc;

// The single-threaded server serializes access to the boot mode across sessions.
PmBootMode boot_mode = PmBootMode_Normal;
u32 boot_mode_setting = 0;

class BootModeService final : public ServiceObject {
    static Result GetBootMode(BootModeService &, const NoData &, u32 &out, Arguments<0, 0> &) {
        out = boot_mode;
        return 0;
    }

    static Result SetMaintenanceBoot(BootModeService &, const NoData &, NoData &, Arguments<0, 0> &) {
        boot_mode = PmBootMode_Maintenance;
        return 0;
    }

public:
    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<BootModeService, NoData, u32, 0, 0, GetBootMode>(0),
            MakeCommand<BootModeService, NoData, NoData, 0, 0, SetMaintenanceBoot>(1),
            MakeCommand<BootModeService, NoData, u32, 0, 0,
                [](BootModeService &, const NoData &, u32 &out, auto &) -> Result {
                    out = boot_mode_setting;
                    return 0;
                }>(2),
            MakeCommand<BootModeService, u32, NoData, 0, 0,
                [](BootModeService &, u32 value, NoData &, auto &) -> Result {
                    if (3 < value)
                        return MAKERESULT(15, 7);
                    boot_mode_setting = value;
                    return 0;
                }>(3),
        });
        return commands.Dispatch(this, request, reply);
    }
};


struct LaunchRequest {
    static constexpr size_t WireBytes = 24;
    u32 flags;
    u32 reserved;
    u64 program_id;
    u8 storage_id;
    u8 padding[7];
};

struct ProcessEventReply {
    static constexpr size_t WireBytes = 16;
    u32 event;
    u32 reserved;
    u64 pid;
};

struct ResourceLimitReply {
    static constexpr size_t WireBytes = 24;
    u64 memory;
    u32 threads;
    u32 events;
    u32 transfer_memories;
    u32 sessions;
};

Result ReadAppletLimits(bool peak, ResourceLimitReply &out) {
    PmResourceLimitValues values{};
    const Result rc = pm::ReadAppletLimits(peak, values);
    if (R_SUCCEEDED(rc)) {
        out = {values.physical_memory, values.thread_count, values.event_count,
               values.transfer_memory_count, values.session_count};
    }
    return rc;
}

class ShellService final : public ServiceObject {
public:
    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<ShellService, LaunchRequest, u64, 0, 0,
                [](ShellService &, const LaunchRequest &in, u64 &pid, auto &) {
                    return pm::Launch({in.program_id, in.storage_id, {}}, in.flags, pid);
                }>(0),
            MakeCommand<ShellService, u64, NoData, 0, 0,
                [](ShellService &, u64 pid, NoData &, auto &) {
                    return pm::Terminate(pid, false);
                }>(1),
            MakeCommand<ShellService, u64, NoData, 0, 0,
                [](ShellService &, u64 program_id, NoData &, auto &) {
                    return pm::Terminate(program_id, true);
                }>(2),
            MakeCommand<ShellService, NoData, NoData, 0, 0,
                [](ShellService &, const NoData &, NoData &, auto &args) -> Result {
                    args.ReturnCopy({pm::GetProcessEvent()});
                    return 0;
                }>(3),
            MakeCommand<ShellService, NoData, ProcessEventReply, 0, 0,
                [](ShellService &, const NoData &, ProcessEventReply &out, auto &) -> Result {
                    const auto event = pm::TakeProcessEvent();
                    out = {event.event, 0, event.process_id};
                    return 0;
                }>(4),
            MakeCommand<ShellService, NoData, NoData, 0, 0,
                [](ShellService &, const NoData &, NoData &, auto &) {
                    return pm::NotifyBootFinished();
                }>(5),
            MakeCommand<ShellService, NoData, u64, 0, 0,
                [](ShellService &, const NoData &, u64 &pid, auto &) {
                    return pm::GetApplicationProcessId(pid);
                }>(6),
            MakeCommand<ShellService, u64, NoData, 0, 0,
                [](ShellService &, u64 bytes, NoData &, auto &) {
                    return pm::BoostSystemMemory(bytes);
                }>(7),
            MakeCommand<ShellService, NoData, NoData, 0, 0,
                [](ShellService &, const NoData &, NoData &, auto &) {
                    return pm::BoostApplicationThreads();
                }>(8),
            MakeCommand<ShellService, NoData, NoData, 0, 0,
                [](ShellService &, const NoData &, NoData &, auto &args) -> Result {
                    args.ReturnCopy({pm::GetBootFinishedEvent()});
                    return 0;
                }>(9),
            MakeCommand<ShellService, NoData, NoData, 0, 0,
                [](ShellService &, const NoData &, NoData &, auto &) {
                    return pm::BoostSystemThreads();
                }>(10),
            MakeCommand<ShellService, u64, u64, 0, 0,
                [](ShellService &, u64 program_id, u64 &pid, auto &) {
                    return pm::GetProcessId(program_id, pid);
                }>(12),
        });
        return commands.Dispatch(this, request, reply);
    }
};

class InformationService final : public ServiceObject {
public:
    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<InformationService, u64, u64, 0, 0,
                [](InformationService &, u64 pid, u64 &program_id, auto &) {
                    return pm::GetProgramId(pid, program_id);
                }>(0),
            MakeCommand<InformationService, NoData, ResourceLimitReply, 0, 0,
                [](InformationService &, const NoData &, ResourceLimitReply &out, auto &) {
                    return ReadAppletLimits(false, out);
                }>(1),
            MakeCommand<InformationService, NoData, ResourceLimitReply, 0, 0,
                [](InformationService &, const NoData &, ResourceLimitReply &out, auto &) {
                    return ReadAppletLimits(true, out);
                }>(2),
        });
        return commands.Dispatch(this, request, reply);
    }
};

class DebugMonitorService final : public ServiceObject {
public:
    bool Dispatch(ConcurrentRequest &request, ConcurrentReply &reply) override {
        static constexpr CommandTable commands({
            MakeCommand<DebugMonitorService, NoData, u32, 0, 1,
                [](DebugMonitorService &, const NoData &, u32 &count, auto &args) {
                    const auto buffer = args.Out(0);
                    return pm::GetExceptionProcesses(buffer.GetPointer(), buffer.GetSize(), count);
                }>(0, {.buffers = BufferMode::Mapped}),
            MakeCommand<DebugMonitorService, u64, NoData, 0, 0,
                [](DebugMonitorService &, u64 pid, NoData &, auto &) {
                    return pm::Start(pid);
                }>(1),
            MakeCommand<DebugMonitorService, u64, u64, 0, 0,
                [](DebugMonitorService &, u64 program_id, u64 &pid, auto &) {
                    return pm::GetProcessId(program_id, pid);
                }>(2),
            MakeCommand<DebugMonitorService, u64, NoData, 0, 0,
                [](DebugMonitorService &, u64 program, NoData &, auto &args) {
                    Handle event = INVALID_HANDLE;
                    const Result rc = pm::HookProgram(program, event);
                    if (R_SUCCEEDED(rc))
                        args.ReturnCopy({event});
                    return rc;
                }>(3),
            MakeCommand<DebugMonitorService, NoData, u64, 0, 0,
                [](DebugMonitorService &, const NoData &, u64 &pid, auto &) {
                    return pm::GetApplicationProcessId(pid);
                }>(4),
            MakeCommand<DebugMonitorService, NoData, NoData, 0, 0,
                [](DebugMonitorService &, const NoData &, NoData &, auto &args) {
                    Handle event = INVALID_HANDLE;
                    const Result rc = pm::HookApplication(event);
                    if (R_SUCCEEDED(rc))
                        args.ReturnCopy({event});
                    return rc;
                }>(5),
            MakeCommand<DebugMonitorService, u32, NoData, 0, 0,
                [](DebugMonitorService &, u32 mask, NoData &, auto &) -> Result {
                    pm::ClearHooks(mask);
                    return 0;
                }>(6),
            MakeCommand<DebugMonitorService, u64, u64, 0, 0,
                [](DebugMonitorService &, u64 pid, u64 &program_id, auto &) {
                    return pm::GetProgramId(pid, program_id);
                }>(7),
        });
        return commands.Dispatch(this, request, reply);
    }
};

ObjectServer server({.advertise_pointer_buffer = false});

}

int main() {
    KUMO_ABORT_RESULT(pm::InitializeProcesses());
    KUMO_ABORT_RESULT(server.Register(
        {"pm:bm", 4, nullptr, [](void *) { return MakeObject<BootModeService>(); }}));
    KUMO_ABORT_RESULT(server.Register(
        {"pm:shell", 8, nullptr, [](void *) { return MakeObject<ShellService>(); }}));
    KUMO_ABORT_RESULT(server.Register(
        {"pm:info", 16, nullptr, [](void *) { return MakeObject<InformationService>(); }}));
    KUMO_ABORT_RESULT(server.Register(
        {"pm:dmnt", 16, nullptr, [](void *) { return MakeObject<DebugMonitorService>(); }}));
    KUMO_ABORT_RESULT(server.Run());
    KUMO_ABORT("PM service loop exited");
}
