/* PSC's ACPI host: immutable boot tables plus one authorized event device. */
#include <switch.h>
#include <kumo/acpi_catalog.hpp>
#include <kumo/platform.hpp>
#include <uacpi/uacpi.h>
#include <uacpi/context.h>
#include <uacpi/utilities.h>
#include <uacpi/resources.h>
#include <uacpi/notify.h>
#include <uacpi/status.h>
#include "psc_pm_manager.hpp"
#include "../source/psc_log.hpp"
#include "../source/acpi/catalog_adapter.h"
#include "../source/acpi/pl061_resources.h"
#include <cstdlib>
#include <algorithm>
#include <memory>
#include <cstdint>
#include <atomic>

namespace {
using kumo::horizon::psc::srv::BeginPowerOff;
using kumo::horizon::psc::srv::DispatchRequest;
using kumo::horizon::psc::srv::EndPowerOff;
using kumo::horizon::psc::srv::Log;
using kumo::horizon::psc::srv::PmState_ShutdownReady;
using kumo::horizon::psc::srv::PmTransitionOrder_ToLowerPowerState;
using kumo::horizon::psc::srv::ResultBusy;
using kumo::horizon::psc::srv::ResultTimedOut;

constexpr u64 ShutdownDispatchTimeoutNs = 5'000'000'000;
constexpr u64 ShutdownTimeoutNs = 20'000'000'000;
constexpr s64 ShutdownRetryIntervalNs = 100'000'000;
constexpr u64 SmcSetConfig = 0xC3000401;
constexpr u64 ConfigItemNeedsShutdown = 65002;
constexpr u64 RequestShutdown = 1;

PscAcpiTableView g_view = {};
kumo::platform::AcpiGedCandidate g_ged = {};
uintptr_t g_mmio = 0;
Pl061Resources g_gpio = {};
uacpi_namespace_node *g_gpio_node = nullptr;

constexpr unsigned GpioDirection = 0x400;
constexpr unsigned GpioSense = 0x404;
constexpr unsigned GpioBothEdges = 0x408;
constexpr unsigned GpioEvent = 0x40c;
constexpr unsigned GpioEnable = 0x410;
constexpr unsigned GpioMaskedStatus = 0x418;
constexpr unsigned GpioClear = 0x41c;

volatile u32 &GpioRegister(unsigned offset) {
    return *reinterpret_cast<volatile u32 *>(g_mmio + offset);
}

void SetGpioEventsEnabled(bool enabled) {
    const u32 pins = g_gpio.pins;
    GpioRegister(GpioEnable) = GpioRegister(GpioEnable) & ~pins;
    if (enabled) {
        GpioRegister(GpioDirection) = GpioRegister(GpioDirection) & ~pins;
        GpioRegister(GpioSense) = GpioRegister(GpioSense) & ~pins;
        GpioRegister(GpioBothEdges) = GpioRegister(GpioBothEdges) & ~pins;
        GpioRegister(GpioEvent) = (GpioRegister(GpioEvent) & ~pins) | g_gpio.active_high;
        GpioRegister(GpioClear) = pins;
        GpioRegister(GpioEnable) = GpioRegister(GpioEnable) | pins;
    }
}

uacpi_status HandleGpioEvents() {
    const u32 pending = GpioRegister(GpioMaskedStatus) & g_gpio.pins;
    GpioRegister(GpioClear) = pending;
    for (unsigned pin = 0; pin < 8; ++pin) {
        if (!(pending & (1u << pin)))
            continue;
        char method[] = "_E00";
        method[3] = static_cast<char>('0' + pin);
        uacpi_namespace_node *node = nullptr;
        if (uacpi_namespace_node_find(g_gpio_node, method, &node) != UACPI_STATUS_OK)
            continue;
        const auto status = uacpi_execute_simple(g_gpio_node, method);
        if (status != UACPI_STATUS_OK)
            return status;
    }
    return UACPI_STATUS_OK;
}
uacpi_namespace_node *g_ged_node = nullptr;
uacpi_namespace_node *g_power_nodes[16] = {};
size_t g_power_count = 0;
Handle g_irq = INVALID_HANDLE;
Event g_shutdown_event = {};
Thread g_irq_thread = {}, g_shutdown_thread = {};
alignas(4096) unsigned char g_irq_stack[0x10000], g_shutdown_stack[0x8000];
Mutex g_work_mutex = 0;
CondVar g_work_cv = 0;
unsigned g_work_active = 0;
/* uACPI runs on the startup thread, then on the IRQ thread. Each
 * initialization or IRQ evaluation starts with a fresh denial flag. */
bool g_resource_denied = false;
bool g_initializing = false;
bool g_init_warning = false;
bool g_too_many_power_buttons = false;
bool g_button_pending = false;
std::atomic_bool g_abort_shutdown{false};
struct AcpiSemaphore {
    Mutex mutex;
    CondVar cv;
    u32 count;
};

void PowerThread(void *) {
    for (;;) {
        if (R_FAILED(eventWait(&g_shutdown_event, UINT64_MAX)) || g_abort_shutdown.load()) {
            return;
        }

        Log("[psc] ACPI power button received; requesting shutdown\n");
        const u64 start = armGetSystemTick();
        u64 transition_id = 0;
        Result rc;
        do {
            rc = DispatchRequest(PmState_ShutdownReady, PmTransitionOrder_ToLowerPowerState, 0, &transition_id);
            if (rc != ResultBusy()) {
                break;
            }
            svcSleepThread(ShutdownRetryIntervalNs);
        } while (armTicksToNs(armGetSystemTick() - start) < ShutdownDispatchTimeoutNs);

        if (R_FAILED(rc)) {
            Log("[psc] ACPI shutdown dispatch failed: 0x%x\n", rc);
            continue;
        }

        rc = BeginPowerOff(transition_id, start, ShutdownTimeoutNs);
        if (rc == ResultTimedOut()) {
            Log("[psc] ACPI shutdown timed out; proceeding with power-off\n");
        } else if (R_FAILED(rc)) {
            Log("[psc] ACPI shutdown interrupted: 0x%x\n", rc);
            continue;
        }

        Log("[psc] ACPI shutdown: invoking firmware power-off\n");
        SecmonArgs args = {};
        args.X[0] = SmcSetConfig;
        args.X[1] = ConfigItemNeedsShutdown;
        args.X[3] = RequestShutdown;
        svcCallSecureMonitor(&args);
        EndPowerOff();
        Log("[psc] ACPI power-off returned: 0x%llx\n", static_cast<unsigned long long>(args.X[0]));
    }
}

uacpi_status OnNotify(uacpi_handle, uacpi_namespace_node *node, uacpi_u64 value) {
    if (value == 0x80) {
        for (size_t i = 0; i < g_power_count; ++i) {
            if (node == g_power_nodes[i]) {
                g_button_pending = true;
                break;
            }
        }
    }
    return UACPI_STATUS_OK;
}

void IrqThread(void *) {
    for (;;) {
        Result rc = svcWaitSynchronizationSingle(g_irq, UINT64_MAX);
        if (R_FAILED(rc)) {
            Log("[psc] ACPI interrupt wait failed: 0x%x\n", rc);
            return;
        }
        g_button_pending = false;
        g_resource_denied = false;
        uacpi_status status;
        if (g_gpio_node) {
            status = HandleGpioEvents();
        } else {
            uacpi_object *irq = uacpi_object_create_integer(g_ged.interrupt);
            if (!irq) {
                Log("[psc] ACPI event allocation failed\n");
                return;
            }
            uacpi_object_array args = {&irq, 1};
            uacpi_namespace_node *method = nullptr;
            const char digits[] = "0123456789ABCDEF";
            char edge_method[] = "_E00";
            edge_method[2] = digits[(g_ged.interrupt >> 4) & 15];
            edge_method[3] = digits[g_ged.interrupt & 15];
            if (g_ged.interrupt < 255 && uacpi_namespace_node_find(g_ged_node, edge_method, &method) == UACPI_STATUS_OK) {
                status = uacpi_execute_simple(g_ged_node, edge_method);
            } else {
                status = uacpi_execute(g_ged_node, "_EVT", &args);
            }
            uacpi_object_unref(irq);
        }
        if (g_resource_denied) {
            Log("[psc] ACPI event used an unsupported resource\n");
        } else if (status != UACPI_STATUS_OK) {
            Log("[psc] ACPI event failed: %s\n", uacpi_status_to_string(status));
        } else if (g_button_pending) {
            eventFire(&g_shutdown_event);
        }
        if (R_FAILED(svcResetSignal(g_irq))) {
            Log("[psc] ACPI interrupt reset failed\n");
            return;
        }
    }
}

uacpi_iteration_decision FindPowerButton(void *, uacpi_namespace_node *node, uacpi_u32) {
    if (g_power_count == sizeof(g_power_nodes) / sizeof(g_power_nodes[0])) {
        g_too_many_power_buttons = true;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    g_power_nodes[g_power_count++] = node;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

uacpi_iteration_decision FindGed(void *, uacpi_namespace_node *node, uacpi_u32) {
    uacpi_resources *resources = nullptr;
    if (uacpi_get_current_resources(node, &resources) != UACPI_STATUS_OK || !resources) {
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    for (uacpi_resource *r = resources->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG; r = UACPI_NEXT_RESOURCE(r)) {
        if (r->type != UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
            continue;
        }
        for (unsigned i = 0; i < r->extended_irq.num_irqs; ++i) {
            if (r->extended_irq.irqs[i] == g_ged.interrupt && r->extended_irq.triggering == UACPI_TRIGGERING_EDGE &&
                r->extended_irq.polarity == UACPI_POLARITY_ACTIVE_HIGH && r->extended_irq.sharing == UACPI_EXCLUSIVE) {
                g_ged_node = node;
            }
        }
    }
    uacpi_free_resources(resources);
    return g_ged_node ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}
uacpi_iteration_decision FindGpio(void *, uacpi_namespace_node *node, uacpi_u32) {
    Pl061Resources resources;
    if (read_pl061_resources(node, &resources) && resources.base == g_ged.physical_address &&
        resources.size == g_ged.size && resources.irq == g_ged.interrupt) {
        g_gpio = resources;
        g_gpio_node = node;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

} // namespace

extern "C" {
uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out) {
    *out = PSC_ACPI_RSDP_ADDRESS;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size size) {
    const void *p = psc_acpi_table_view_map(&g_view, addr, size);
    if (p) {
        return const_cast<void *>(p);
    }
    if (!size || addr < g_ged.physical_address || addr - g_ged.physical_address > g_ged.size ||
        size > g_ged.size - (addr - g_ged.physical_address)) {
        g_resource_denied = true;
        return UACPI_MAP_FAILED;
    }
    if (!g_mmio && R_FAILED(kumo::platform::MapIo(&g_mmio, g_ged.physical_address, g_ged.size))) {
        g_resource_denied = true;
        return UACPI_MAP_FAILED;
    }
    return reinterpret_cast<void *>(g_mmio + (addr - g_ged.physical_address));
}

void uacpi_kernel_unmap(void *, uacpi_size) { /* Mappings live for PSC's lifetime. */ }
void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *message) {
    if (level <= UACPI_LOG_WARN) {
        if (g_initializing) {
            g_init_warning = true;
        }
        Log("[psc] uACPI: %s", message);
    }
}

void *uacpi_kernel_alloc(uacpi_size size) {
    return std::malloc(size ? size : 1);
}

void uacpi_kernel_free(void *p) {
    std::free(p);
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    return armTicksToNs(armGetSystemTick());
}

void uacpi_kernel_stall(uacpi_u8 us) {
    svcSleepThread(static_cast<s64>(us) * 1000);
}

void uacpi_kernel_sleep(uacpi_u64 ms) {
    svcSleepThread(ms > INT64_MAX / 1000000 ? INT64_MAX : static_cast<s64>(ms * 1000000));
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 n) {
    auto *s = static_cast<AcpiSemaphore *>(std::calloc(1, sizeof(AcpiSemaphore)));
    if (s) {
        s->count = n;
    }
    return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle h) {
    std::free(h);
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    u64 id = 0;
    if (R_FAILED(svcGetThreadId(&id, CUR_THREAD_HANDLE))) {
        return UACPI_THREAD_ID_NONE;
    }
    return reinterpret_cast<void *>(static_cast<uintptr_t>(id));
}
/* uACPI only receives events on PSC threads: no callback runs in kernel IRQ
   context. Sleep-state APIs requiring interrupt masking are not used here. */
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    return 0;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state) {}
uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 timeout) {
    auto *s = static_cast<AcpiSemaphore *>(h);
    if (!s) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    mutexLock(&s->mutex);
    const u64 start = armTicksToNs(armGetSystemTick());
    while (!s->count) {
        if (!timeout) {
            mutexUnlock(&s->mutex);
            return UACPI_STATUS_TIMEOUT;
        }
        u64 delay = UINT64_MAX;
        if (timeout != 0xffff) {
            u64 elapsed = armTicksToNs(armGetSystemTick()) - start, max = static_cast<u64>(timeout) * 1000000;
            if (elapsed >= max) {
                mutexUnlock(&s->mutex);
                return UACPI_STATUS_TIMEOUT;
            }
            delay = max - elapsed;
        }
        Result rc = condvarWaitTimeout(&s->cv, &s->mutex, delay);
        if (R_FAILED(rc) && !s->count) {
            mutexUnlock(&s->mutex);
            return UACPI_STATUS_TIMEOUT;
        }
    }
    --s->count;
    mutexUnlock(&s->mutex);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_signal_semaphore(uacpi_handle h) {
    auto *s = static_cast<AcpiSemaphore *>(h);
    mutexLock(&s->mutex);
    ++s->count;
    condvarWakeOne(&s->cv);
    mutexUnlock(&s->mutex);
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *) {
    g_resource_denied = true;
    return UACPI_STATUS_UNIMPLEMENTED;
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32, uacpi_interrupt_handler, uacpi_handle, uacpi_handle *) {
    g_resource_denied = true;
    return UACPI_STATUS_UNIMPLEMENTED;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler, uacpi_handle) {
    g_resource_denied = true;
    return UACPI_STATUS_UNIMPLEMENTED;
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
    return std::calloc(1, sizeof(Mutex));
}

void uacpi_kernel_free_spinlock(uacpi_handle h) {
    std::free(h);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle h) {
    mutexLock(static_cast<Mutex *>(h));
    return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle h, uacpi_cpu_flags) {
    mutexUnlock(static_cast<Mutex *>(h));
}

uacpi_handle uacpi_kernel_create_work_item(void) {
    return std::malloc(1);
}

void uacpi_kernel_free_work_item(uacpi_handle h) {
    std::free(h);
}

void uacpi_kernel_schedule_work(uacpi_work_type, uacpi_handle, uacpi_work_handler handler, uacpi_handle ctx) {
    mutexLock(&g_work_mutex);
    ++g_work_active;
    mutexUnlock(&g_work_mutex);
    handler(ctx);
    mutexLock(&g_work_mutex);
    --g_work_active;
    condvarWakeAll(&g_work_cv);
    mutexUnlock(&g_work_mutex);
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    mutexLock(&g_work_mutex);
    while (g_work_active) {
        condvarWait(&g_work_cv, &g_work_mutex);
    }
    mutexUnlock(&g_work_mutex);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address, uacpi_handle *) {
    g_resource_denied = true;
    return UACPI_STATUS_UNIMPLEMENTED;
}

void uacpi_kernel_pci_device_close(uacpi_handle) {}
#define PCI_READ(bits)                                                                                                 \
    uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle, uacpi_size, uacpi_u##bits *) {                              \
        g_resource_denied = true;                                                                                      \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
#define PCI_WRITE(bits)                                                                                                \
    uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle, uacpi_size, uacpi_u##bits) {                               \
        g_resource_denied = true;                                                                                      \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
PCI_READ(8)
PCI_READ(16)
PCI_READ(32)
PCI_WRITE(8)
PCI_WRITE(16)
PCI_WRITE(32)

uacpi_status uacpi_kernel_io_map(uacpi_io_addr, uacpi_size, uacpi_handle *) {
    g_resource_denied = true;
    return UACPI_STATUS_UNIMPLEMENTED;
}

void uacpi_kernel_io_unmap(uacpi_handle) {}
#define IO_READ(bits)                                                                                                  \
    uacpi_status uacpi_kernel_io_read##bits(uacpi_handle, uacpi_size, uacpi_u##bits *) {                               \
        g_resource_denied = true;                                                                                      \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
#define IO_WRITE(bits)                                                                                                 \
    uacpi_status uacpi_kernel_io_write##bits(uacpi_handle, uacpi_size, uacpi_u##bits) {                                \
        g_resource_denied = true;                                                                                      \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
IO_READ(8)
IO_READ(16)
IO_READ(32)
IO_WRITE(8)
IO_WRITE(16)
IO_WRITE(32)

}

namespace {

constexpr size_t CatalogCapacity = 0x80000;
constexpr size_t CatalogReadChunkSize = 48;
using CatalogBuffer = std::unique_ptr<unsigned char, decltype(&std::free)>;

bool LoadAcpiTables(CatalogBuffer &catalog, CatalogBuffer &xsdt) {
    u64 size = 0;
    if (!kumo::platform::ReadAcpiCatalog(0, nullptr, 0, &size) || size < sizeof(kumo::platform::AcpiCatalogHeader) || size > CatalogCapacity) {
        Log("[psc] ACPI catalog unavailable\n");
        return false;
    }
    catalog.reset(static_cast<unsigned char *>(std::malloc(size)));
    xsdt.reset(static_cast<unsigned char *>(std::malloc(CatalogCapacity)));
    if (!catalog || !xsdt) {
        Log("[psc] ACPI out of memory\n");
        return false;
    }

    for (u64 offset = 0; offset < size;) {
        const size_t chunk_size = std::min<u64>(size - offset, CatalogReadChunkSize);
        if (!kumo::platform::ReadAcpiCatalog(offset, catalog.get() + offset, chunk_size, nullptr)) {
            Log("[psc] ACPI catalog read failed\n");
            return false;
        }
        offset += chunk_size;
    }

    if (!psc_acpi_table_view_init(&g_view, catalog.get(), size, xsdt.get(), CatalogCapacity)) {
        Log("[psc] ACPI catalog invalid\n");
        return false;
    }
    return true;
}

bool InitializeAcpiNamespace() {
    kumo::platform::Initialize(kumo::platform::IoPool_Acpi);
    uacpi_context_set_log_level(UACPI_LOG_WARN);
    uacpi_context_set_loop_timeout(2);
    g_initializing = true;
    g_init_warning = false;
    g_resource_denied = false;
    g_too_many_power_buttons = false;
    uacpi_status st = uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL);
    if (st == UACPI_STATUS_OK) {
        st = uacpi_namespace_load();
    }
    if (st == UACPI_STATUS_OK) {
        st = uacpi_find_devices("ACPI0013", FindGed, nullptr);
    }
    if (st == UACPI_STATUS_OK) {
        st = uacpi_find_devices("PNP0C0C", FindPowerButton, nullptr);
    }
    if (st == UACPI_STATUS_OK && !g_ged_node) {
        st = uacpi_find_devices(PL061_ACPI_ID, FindGpio, nullptr);
    }
    if (st == UACPI_STATUS_OK && (g_ged_node || g_gpio_node) && g_power_count) {
        st = uacpi_install_notify_handler(uacpi_namespace_root(), OnNotify, nullptr);
    }
    g_initializing = false;
    if (st != UACPI_STATUS_OK) {
        Log("[psc] ACPI initialization failed: %s\n", uacpi_status_to_string(st));
        return false;
    }
    if (g_init_warning || g_resource_denied) {
        Log("[psc] ACPI initialization reported a warning or denied resource access\n");
        return false;
    }
    if ((!g_ged_node && !g_gpio_node) || !g_power_count || g_too_many_power_buttons) {
        Log("[psc] ACPI GED or power-button namespace is unsupported\n");
        return false;
    }
    return true;
}

Result StartAcpiThreads() {
    Result rc = eventCreate(&g_shutdown_event, true);
    const bool event_created = R_SUCCEEDED(rc);
    bool power_created = false;
    bool irq_created = false;
    bool power_started = false;
    bool gpio_enabled = false;
    s32 priority = 0;
    if (R_SUCCEEDED(rc)) {
        rc = svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    }
    if (R_SUCCEEDED(rc)) {
        rc = threadCreate(&g_shutdown_thread, PowerThread, nullptr, g_shutdown_stack, sizeof(g_shutdown_stack),
                          priority, -2);
        power_created = R_SUCCEEDED(rc);
    }
    if (R_SUCCEEDED(rc)) {
        rc = threadCreate(&g_irq_thread, IrqThread, nullptr, g_irq_stack, sizeof(g_irq_stack), priority, -2);
        irq_created = R_SUCCEEDED(rc);
    }
    if (R_SUCCEEDED(rc)) {
        /* PL061 aggregates pin edges onto a level-triggered parent IRQ. */
        constexpr u32 InterruptEdge = 0;
        constexpr u32 InterruptLevel = 1;
        rc = svcCreateInterruptEvent(&g_irq, g_ged.interrupt, g_gpio_node ? InterruptLevel : InterruptEdge);
    }
    if (R_SUCCEEDED(rc) && g_gpio_node) {
        if (!g_mmio) {
            rc = kumo::platform::MapIo(&g_mmio, g_ged.physical_address, g_ged.size);
        }
        if (R_SUCCEEDED(rc)) {
            SetGpioEventsEnabled(true);
            gpio_enabled = true;
        }
    }
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_shutdown_thread);
        power_started = R_SUCCEEDED(rc);
    }
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_irq_thread);
    }
    if (R_FAILED(rc)) {
        if (gpio_enabled)
            SetGpioEventsEnabled(false);
        Log("[psc] ACPI interrupt setup failed: 0x%x\n", rc);
        if (g_irq != INVALID_HANDLE) {
            svcCloseHandle(g_irq);
            g_irq = INVALID_HANDLE;
        }
        if (power_started) {
            g_abort_shutdown.store(true);
            eventFire(&g_shutdown_event);
            threadWaitForExit(&g_shutdown_thread);
        }
        if (irq_created) {
            threadClose(&g_irq_thread);
        }
        if (power_created) {
            threadClose(&g_shutdown_thread);
        }
        if (event_created) {
            eventClose(&g_shutdown_event);
        }
    }
    return rc;
}

} // namespace

namespace kumo::horizon::psc::srv {
void StartAcpiEvents() {
    if (!kumo::platform::GetAcpiGedCandidate(&g_ged)) {
        Log("[psc] ACPI GED unavailable\n");
        return;
    }
    CatalogBuffer catalog(nullptr, std::free);
    CatalogBuffer xsdt(nullptr, std::free);
    if (!LoadAcpiTables(catalog, xsdt)) {
        return;
    }

    if (!InitializeAcpiNamespace() || R_FAILED(StartAcpiThreads())) {
        uacpi_state_reset();
        g_view = {};
        return;
    }

    /* The IRQ worker uses both table buffers for the lifetime of PSC. */
    catalog.release();
    xsdt.release();
    if (g_gpio_node)
        Log("[psc] ACPI PL061 ready: IRQ %u, pins 0x%x\n", g_ged.interrupt, g_gpio.pins);
    else
        Log("[psc] ACPI GED ready: IRQ %u\n", g_ged.interrupt);
}
} // namespace kumo::horizon::psc::srv
