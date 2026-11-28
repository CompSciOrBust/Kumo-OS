#include <agw/runtime.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <switch.h>

using namespace agw::sdk;
namespace {
constexpr u64 GatewayId = 0x01000000000010FA;
std::atomic<bool> active{};
void Log(const char *s) { svcOutputDebugString(s, std::strlen(s)); }
using HandlerContext = HttpContext;
AGW_GET(1, "/api/v1/lifecycle/ready", Ready) { context.Send(200, "text/plain", "ready"); }
AGW_GET(2, "/api/v1/lifecycle/active", Active) {
    context.Send(200, "text/plain", active.load() ? "yes" : "no");
}
AGW_GET(3, "/api/v1/lifecycle/hold", Hold) {
    active = true;
    Log("[gateway_lifecycle] handler entered\n");
    for (;;) {
        bool cancelled = false;
        const auto rc = context.Cancelled(cancelled);
        if (context.StopRequested()) { Log("[gateway_lifecycle] handler saw stop\n"); break; }
        if (R_FAILED(rc)) { Log("[gateway_lifecycle] handler saw transport loss\n"); break; }
        if (cancelled) { Log("[gateway_lifecycle] handler saw cancellation\n"); break; }
        svcSleepThread(10'000'000);
    }
    // Keep the worker alive briefly after observing the signal so the test
    // can verify that Run() does not return before joining it.
    svcSleepThread(300'000'000);
    active = false;
    Log("[gateway_lifecycle] handler exited\n");
}
AGW_GET(4, "/api/v1/lifecycle/restart-gateway", RestartGateway) {
    (void)context;
    auto rc = pmshellInitialize();
    if (R_FAILED(rc)) { Log("[gateway_lifecycle] FAIL pm init\n"); return; }
    rc = pmshellTerminateProgram(GatewayId);
    if (R_FAILED(rc)) { Log("[gateway_lifecycle] FAIL gateway terminate\n"); pmshellExit(); return; }
    Log("[gateway_lifecycle] gateway termination requested\n");
    const NcmProgramLocation location{.program_id = GatewayId, .storageID = NcmStorageId_BuiltInSystem};
    u64 pid = 0;
    for (int i = 0; i < 100; ++i) {
        svcSleepThread(100'000'000);
        rc = pmshellLaunchProgram(0, &location, &pid);
        if (R_SUCCEEDED(rc)) break;
    }
    pmshellExit();
    Log(R_SUCCEEDED(rc) ? "[gateway_lifecycle] gateway relaunched\n" : "[gateway_lifecycle] FAIL gateway relaunch\n");
}
// This handler requests its own runtime to stop after completing its reply.
AGW_GET(5, "/api/v1/lifecycle/stop", Stop);
constexpr auto Routes = MakeRouteRegistry(Ready_route, Active_route, Hold_route, RestartGateway_route, Stop_route);
auto runtime = MakeRuntime<4>(Routes);
void Stop(HttpContext &context) {
    context.Send(200, "text/plain", "stopping");
    runtime.RequestStop();
}
}
int main() {
    const auto rc = runtime.Run();
    Log(R_SUCCEEDED(rc) ? "[gateway_lifecycle] runtime stopped\n" : "[gateway_lifecycle] FAIL runtime returned error\n");
    svcSleepThread(5'000'000'000);
    return R_FAILED(rc) ? 1 : 0;
}
