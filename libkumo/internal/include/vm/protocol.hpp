#pragma once

#include <kumo/vm.h>

namespace kumo::vm::wire {

inline constexpr char ServiceName[] = "vm:use";
inline constexpr char ConfigService[] = "vm:cfg";
enum class ConfigCommand : u32 {
    Add, AddPersistent, RemoveInstance, RemoveInstancePersistent,
    RemoveCredential, RemoveCredentialPersistent
};
inline constexpr u32 Actions = (1u << (VmGetNetworkUsage + 1)) - 1;
enum RootCommand : u32 { GetProtocol, OpenOperation };
enum OperationCommand : u32 { Begin, GetEvent, GetResult, GetStateResult, GetInfoResult, BeginUsage, GetUsageResult };

struct Request {
    static constexpr size_t WireBytes = 16;
    u32 action;
    u32 port;
    s64 offset;
};

struct UsageRequest {
    static constexpr size_t WireBytes = 32;
    VmUsageWindow window;
    u32 action;
    u32 reserved;
};

constexpr bool IsUsageAction(u32 action) {
    return action == VmGetCpuUsage || action == VmGetNetworkUsage;
}

static_assert(sizeof(Request) == 16);
static_assert(sizeof(VmOperationResult) == 64);
static_assert(sizeof(VmProtocol) == 20);
static_assert(sizeof(VmStateResult) == 12);
static_assert(sizeof(VmInfo) == 1249);
static_assert(sizeof(VmUsageWindow) == 24);
static_assert(sizeof(UsageRequest) == 32);
static_assert(sizeof(VmUsageSample) == 32);
static_assert(sizeof(VmUsageHistory) == 9248);

} // namespace kumo::vm::wire
