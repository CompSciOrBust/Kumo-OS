/* PSC and its hosted time services, using libnx and the project IPC runtime. */
#include "psc_pm_manager.hpp"
#ifdef KUMO_ACPI_PERMISSION_TEST
#include <kumo/acpi_catalog.hpp>
#include <kumo/platform.hpp>
#endif
#include "../source/psc_log.hpp"
#include "time/timesrv_core.hpp"
#include "time/timesrv_ipc.hpp"
#include "time/timesrv_sntp.hpp"

extern "C" {
u32 __nx_applet_type = AppletType_None;
void __libnx_initheap() {
    alignas(16) static unsigned char heap[4 * 1024 * 1024];
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = reinterpret_cast<char *>(heap);
    fake_heap_end = reinterpret_cast<char *>(heap + sizeof(heap));
}
void __appInit() {
    KUMO_ABORT_RESULT(smInitialize());
}
void __appExit() {
    smExit();
}
void __libnx_exit(int) {
    KUMO_ABORT("psc exited");
}
}
namespace kumo::horizon::psc::srv {
void InitializeServer();
void StartAcpiEvents();
[[noreturn]] void LoopServer();
} // namespace kumo::horizon::psc::srv
#ifdef KUMO_ACPI_PERMISSION_TEST
static void ProbeAcpiPermissions() {
    using kumo::horizon::psc::srv::Log;
    kumo::platform::AcpiGedCandidate ged = {};
    Handle pool = INVALID_HANDLE;
    Handle region = INVALID_HANDLE;
    Handle irq = INVALID_HANDLE;
    Handle unexpected = INVALID_HANDLE;
    Result rc = 0;
    bool ok = kumo::platform::GetAcpiGedCandidate(&ged);
    constexpr u64 PageSize = 0x1000;
    const u64 ged_page = ged.physical_address & ~(PageSize - 1);

    if (ok) {
        rc = svcCreateIoPool(&pool, kumo::platform::IoPool_Acpi);
        ok = R_SUCCEEDED(rc);
    }

    if (ok) {
        rc = svcCreateIoRegion(&unexpected, pool, ged_page + PageSize, PageSize, MemoryMapping_IoRegister, Perm_Rw);
        if (R_SUCCEEDED(rc)) {
            svcCloseHandle(unexpected);
        }
        ok = R_FAILED(rc);
    }
    if (ok) {
        rc = svcCreateIoRegion(&unexpected, pool, ged_page, PageSize, MemoryMapping_Memory, Perm_Rw);
        if (R_SUCCEEDED(rc)) {
            svcCloseHandle(unexpected);
        }
        ok = R_FAILED(rc);
    }
    if (ok) {
        rc = svcCreateIoRegion(&region, pool, ged_page, PageSize, MemoryMapping_IoRegister, Perm_Rw);
        ok = R_SUCCEEDED(rc);
    }
    if (ok) {
        rc = svcCreateInterruptEvent(&unexpected, ged.interrupt + 1, 0 /* edge */);
        if (R_SUCCEEDED(rc)) {
            svcCloseHandle(unexpected);
        }
        ok = R_FAILED(rc);
    }
    if (ok) {
        rc = svcCreateInterruptEvent(&unexpected, ged.interrupt, 1 /* level */);
        if (R_SUCCEEDED(rc)) {
            svcCloseHandle(unexpected);
        }
        ok = R_FAILED(rc);
    }
    if (ok) {
        rc = svcCreateInterruptEvent(&irq, ged.interrupt, 0 /* edge */);
        ok = R_SUCCEEDED(rc);
    }
    if (irq != INVALID_HANDLE) {
        svcCloseHandle(irq);
    }
    if (region != INVALID_HANDLE) {
        svcCloseHandle(region);
    }
    if (pool != INVALID_HANDLE) {
        svcCloseHandle(pool);
    }
    Log("[psc] ACPI permission probe: %s (rc=0x%x)\n", ok ? "PASS" : "FAIL", rc);
}
#endif
int main(int, char **) {
    kumo::horizon::psc::srv::Log("[psc] starting\n");
#ifdef KUMO_ACPI_PERMISSION_TEST
    ProbeAcpiPermissions();
#endif
    kumo::horizon::psc::srv::InitializeManager();
    kumo::horizon::psc::srv::InitializeServer();
    kumo::horizon::psc::srv::StartAcpiEvents();
    kumo::horizon::timesrv::srv::InitializeCore();
    kumo::horizon::timesrv::srv::InitializeTimeServer();
    kumo::horizon::timesrv::srv::StartSntpClient();
    kumo::horizon::psc::srv::Log("[psc] serving psc:m, psc:c and time services\n");
    kumo::horizon::psc::srv::LoopServer();
}
