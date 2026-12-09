#include <uacpi/uacpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/status.h>
#include <uacpi/context.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <uacpi/resources.h>
#include <uacpi/internal/namespace.h>
#include <uacpi/internal/types.h>
#include "acpi_catalog.h"
#include "efi_spec_defs.h"
#include "horizon_boot_params.h"
#include "efi_utils.h"
#include "catalog_adapter.h"
#include "pl061_resources.h"

/* No real device accesses during discovery, including regions that overlap
 * catalog backing. A denied MMIO operation invalidates all probe results. */
#define PROBE_MMIO(bits)                                                                                               \
    uacpi_u##bits uacpi_kernel_mmio_read##bits(void *p) {                                                              \
        (void)p;                                                                                                       \
        g_denied = 1;                                                                                                  \
        return 0;                                                                                                      \
    }                                                                                                                  \
    void uacpi_kernel_mmio_write##bits(void *p, uacpi_u##bits value) {                                                 \
        (void)p;                                                                                                       \
        (void)value;                                                                                                   \
        g_denied = 1;                                                                                                  \
    }
static int g_denied;
PROBE_MMIO(8)
PROBE_MMIO(16)
PROBE_MMIO(32)
PROBE_MMIO(64)

static EFI_BOOT_SERVICES *g_bs;
static EFI_TEXT_OUT *g_console;
static PscAcpiTableView g_view;
static unsigned int g_allocations;

typedef struct {
    unsigned int device_count;
    unsigned int region_count;
    unsigned int interrupt_count;
    uacpi_u64 region_base;
    uacpi_u64 region_size;
    uacpi_u32 interrupt;
    uacpi_u8 triggering;
    uacpi_u8 polarity;
    uacpi_u8 sharing;
} GedDiscovery;

static GedDiscovery g_ged;

typedef struct {
    Pl061Resources resources;
    unsigned int count;
} GpioDiscovery;

static uacpi_iteration_decision probe_pl061(void *ctx, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    GpioDiscovery *gpio = ctx;
    Pl061Resources resources;
    if (read_pl061_resources(node, &resources)) {
        gpio->resources = resources;
        ++gpio->count;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}
typedef struct {
    uacpi_u32 count;
} ProbeSemaphore;

/* Boot-time discovery host layer: table mappings only, no live hardware. */
uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *a) {
    *a = PSC_ACPI_RSDP_ADDRESS;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr a, uacpi_size n) {
    const void *p = psc_acpi_table_view_map(&g_view, a, n);
    if (!p) {
        g_denied = 1;
    }
    return p ? (void *)p : UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *p, uacpi_size n) {
    (void)p;
    (void)n;
}

void uacpi_kernel_log(uacpi_log_level l, const uacpi_char *s) {
    if (l <= UACPI_LOG_WARN) {
        g_denied = 1;
        print(g_console, "[acpi discovery] ");
        print(g_console, s);
    }
}

void *uacpi_kernel_alloc(uacpi_size s) {
    void *p = 0;
    if (g_bs->AllocatePool(EfiLoaderData, s ? s : 1, &p) != EFI_SUCCESS) {
        return 0;
    }
    ++g_allocations;
    return p;
}

void uacpi_kernel_free(void *p) {
    if (p) {
        ((EFI_STATUS(*)(void *))g_bs->FreePool)(p);
        --g_allocations;
    }
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    uacpi_u64 t, f;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f) {
        g_denied = 1;
        return 0;
    }
    return (t / f) * 1000000000ULL + ((t % f) * 1000000000ULL) / f;
}

void uacpi_kernel_stall(uacpi_u8 x) {
    ((EFI_STATUS(*)(ULL))g_bs->Stall)(x);
}

void uacpi_kernel_sleep(uacpi_u64 x) {
    if (x > 1000) {
        g_denied = 1;
        return;
    }
    while (x--) {
        ((EFI_STATUS(*)(ULL))g_bs->Stall)(1000);
    }
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 n) {
    ProbeSemaphore *s = uacpi_kernel_alloc(sizeof(*s));
    if (s) {
        s->count = n;
    }
    return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle h) {
    uacpi_kernel_free(h);
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    return (void *)1;
}
/* The probe is single-threaded: it installs no IRQs and refuses deferred work.
 * These hooks are not suitable for the eventual runtime PSC integration. */
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    return 0;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state s) {
    (void)s;
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 t) {
    ProbeSemaphore *s = h;
    if (s && s->count) {
        --s->count;
        return UACPI_STATUS_OK;
    }
    if (t) {
        g_denied = 1;
    }
    return UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle h) {
    ProbeSemaphore *s = h;
    if (s) {
        ++s->count;
    } else {
        g_denied = 1;
    }
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *r) {
    (void)r;
    g_denied = 1;
    return UACPI_STATUS_UNIMPLEMENTED;
}
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 i, uacpi_interrupt_handler f, uacpi_handle c,
                                                    uacpi_handle *o) {
    (void)i;
    (void)f;
    (void)c;
    (void)o;
    g_denied = 1;
    return UACPI_STATUS_UNIMPLEMENTED;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler f, uacpi_handle h) {
    (void)f;
    (void)h;
    g_denied = 1;
    return UACPI_STATUS_UNIMPLEMENTED;
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
    return uacpi_kernel_alloc(1);
}

void uacpi_kernel_free_spinlock(uacpi_handle h) {
    uacpi_kernel_free(h);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle h) {
    (void)h;
    return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle h, uacpi_cpu_flags f) {
    (void)h;
    (void)f;
}

uacpi_handle uacpi_kernel_create_work_item(void) {
    return uacpi_kernel_alloc(1);
}

void uacpi_kernel_free_work_item(uacpi_handle h) {
    uacpi_kernel_free(h);
}

void uacpi_kernel_schedule_work(uacpi_work_type t, uacpi_handle w, uacpi_work_handler f, uacpi_handle c) {
    (void)t;
    (void)w;
    (void)f;
    (void)c;
    g_denied = 1;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle *h) {
    (void)a;
    (void)h;
    g_denied = 1;
    return UACPI_STATUS_UNIMPLEMENTED;
}

void uacpi_kernel_pci_device_close(uacpi_handle h) {
    (void)h;
}
#define PCI_READ(bits)                                                                                                 \
    uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits *v) {                         \
        (void)h;                                                                                                       \
        (void)o;                                                                                                       \
        (void)v;                                                                                                       \
        g_denied = 1;                                                                                                  \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
#define PCI_WRITE(bits)                                                                                                \
    uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits v) {                         \
        (void)h;                                                                                                       \
        (void)o;                                                                                                       \
        (void)v;                                                                                                       \
        g_denied = 1;                                                                                                  \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
PCI_READ(8)
PCI_READ(16)
PCI_READ(32)
PCI_WRITE(8)
PCI_WRITE(16)
PCI_WRITE(32)

uacpi_status uacpi_kernel_io_map(uacpi_io_addr a, uacpi_size n, uacpi_handle *h) {
    (void)a;
    (void)n;
    (void)h;
    g_denied = 1;
    return UACPI_STATUS_UNIMPLEMENTED;
}

void uacpi_kernel_io_unmap(uacpi_handle h) {
    (void)h;
}
#define IO_READ(bits)                                                                                                  \
    uacpi_status uacpi_kernel_io_read##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits *v) {                          \
        (void)h;                                                                                                       \
        (void)o;                                                                                                       \
        (void)v;                                                                                                       \
        g_denied = 1;                                                                                                  \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
#define IO_WRITE(bits)                                                                                                 \
    uacpi_status uacpi_kernel_io_write##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits v) {                          \
        (void)h;                                                                                                       \
        (void)o;                                                                                                       \
        (void)v;                                                                                                       \
        g_denied = 1;                                                                                                  \
        return UACPI_STATUS_UNIMPLEMENTED;                                                                             \
    }
IO_READ(8)
IO_READ(16)
IO_READ(32)
IO_WRITE(8)
IO_WRITE(16)
IO_WRITE(32)

/* Uses the pinned uACPI internals until a public operation-region accessor exists. */
static uacpi_iteration_decision probe_region(void *ctx, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)ctx;
    (void)depth;
    if (uacpi_namespace_read_lock() != UACPI_STATUS_OK) {
        g_denied = 1;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    uacpi_object *obj = uacpi_namespace_node_get_object_typed(node, UACPI_OBJECT_OPERATION_REGION_BIT);
    uacpi_u64 addr = 0, length = 0;
    int found = 0;
    if (obj && obj->op_region && obj->op_region->space == UACPI_ADDRESS_SPACE_SYSTEM_MEMORY) {
        addr = obj->op_region->offset;
        length = obj->op_region->length;
        found = 1;
    }
    uacpi_namespace_read_unlock();
    if (found) {
        ++g_ged.region_count;
        g_ged.region_base = addr;
        g_ged.region_size = length;
        print_hex_labeled(g_console, "GED region:", addr);
        print_hex_labeled(g_console, "GED length:", length);
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision probe_ged(void *ctx, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)ctx;
    (void)depth;
    ++g_ged.device_count;
    uacpi_resources *list = 0;
    if (uacpi_get_current_resources(node, &list) != UACPI_STATUS_OK || !list) {
        g_denied = 1;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    for (uacpi_resource *r = list->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG; r = UACPI_NEXT_RESOURCE(r)) {
        if (r->type != UACPI_RESOURCE_TYPE_EXTENDED_IRQ || r->extended_irq.direction != UACPI_CONSUMER ||
            r->extended_irq.source.index_present || r->extended_irq.source.length != 0) {
            g_denied = 1;
            continue;
        }
        for (unsigned int i = 0; i < r->extended_irq.num_irqs; ++i) {
            ++g_ged.interrupt_count;
            g_ged.interrupt = r->extended_irq.irqs[i];
            g_ged.triggering = r->extended_irq.triggering;
            g_ged.polarity = r->extended_irq.polarity;
            g_ged.sharing = r->extended_irq.sharing;
            print_hex_labeled(g_console, "GED irq:", r->extended_irq.irqs[i]);
            print_hex_labeled(g_console, "GED edge:", r->extended_irq.triggering);
            print_hex_labeled(g_console, "GED polarity:", r->extended_irq.polarity);
        }
    }
    uacpi_free_resources(list);
    if (uacpi_namespace_for_each_child(node, probe_region, 0, UACPI_OBJECT_OPERATION_REGION_BIT, UACPI_MAX_DEPTH_ANY,
                                       0) != UACPI_STATUS_OK) {
        g_denied = 1;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* The firmware is the source of the candidate; this rejects known conflicts,
 * but is not proof that otherwise unclassified device space is unowned. */
static int overlap(ULL a, ULL len, ULL b, ULL b_len) {
    if (!len || !b_len || a > ~0ULL - len || b > ~0ULL - b_len) {
        return 1;
    }
    return a < b + b_len && b < a + len;
}

static int candidate_is_safe(EFI_BOOT_SERVICES *bs, const KBootParameters *p) {
    if (!g_ged.region_size || g_ged.region_base > ~0ULL - g_ged.region_size || g_ged.interrupt < 32 || g_ged.interrupt >= 1020 ||
        (g_ged.triggering != UACPI_TRIGGERING_EDGE && g_ged.triggering != UACPI_TRIGGERING_LEVEL) ||
        g_ged.polarity != UACPI_POLARITY_ACTIVE_HIGH || g_ged.sharing != UACPI_EXCLUSIVE) {
        return 0;
    }
    ULL page = g_ged.region_base & ~4095ULL;
    if (page > ~0ULL - 4096 || g_ged.region_base + g_ged.region_size > page + 4096) {
        return 0;
    }
    if (overlap(page, 4096, p->gic_distributor_base, 0x10000) ||
        overlap(page, 4096, p->gic_redistributor_base, p->gic_redistributor_size) ||
        overlap(page, 4096, p->uart_base, 0x1000)) {
        return 0;
    }
    if (p->pci_ecam_base) {
        if (p->pci_start_bus > p->pci_end_bus || p->pci_end_bus > 255) {
            return 0;
        }
        if (overlap(page, 4096, p->pci_ecam_base, ((ULL)p->pci_end_bus - p->pci_start_bus + 1) << 20)) {
            return 0;
        }
    }
    for (unsigned int i = 0; i < p->pci_mmio_count && i < HORIZON_BOOT_PARAMS_MAX_PCI_MMIO; ++i) {
        if (overlap(page, 4096, p->pci_mmio[i].base, p->pci_mmio[i].size)) {
            return 0;
        }
    }
    ULL size = 0, key, stride = 0;
    unsigned int version;
    bs->GetMemoryMap(&size, 0, &key, &stride, &version);
    if (stride < sizeof(EFI_MEMORY_DESCRIPTOR) || stride > ~0ULL / 8 || size > ~0ULL - 8 * stride) {
        return 0;
    }
    size += 8 * stride;
    void *map = 0;
    if (bs->AllocatePool(EfiLoaderData, size, &map) != EFI_SUCCESS) {
        return 0;
    }
    int safe = 0;
    if (bs->GetMemoryMap(&size, map, &key, &stride, &version) == EFI_SUCCESS &&
        stride >= sizeof(EFI_MEMORY_DESCRIPTOR)) {
        safe = 1;
        for (ULL off = 0; off + sizeof(EFI_MEMORY_DESCRIPTOR) <= size; off += stride) {
            const EFI_MEMORY_DESCRIPTOR *d = (const void *)((const char *)map + off);
            if (d->NumberOfPages > (~0ULL >> 12)) {
                safe = 0;
                break;
            }
            if (d->Type != EfiMemoryMappedIO && overlap(page, 4096, d->PhysicalStart, d->NumberOfPages << 12)) {
                safe = 0;
                break;
            }
        }
    }
    ((EFI_STATUS(*)(void *))bs->FreePool)(map);
    return safe;
}
static int discover_ged(EFI_TEXT_OUT *console) {
    uacpi_context_set_log_level(UACPI_LOG_WARN);
    uacpi_context_set_loop_timeout(2);
    uacpi_status status = uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL);
    if (status != UACPI_STATUS_OK) {
        print_hex_labeled(console, "ACPI init:", status);
        return 0;
    }
    struct acpi_fadt *fadt = 0;
    if (uacpi_table_fadt(&fadt) != UACPI_STATUS_OK || !fadt || !(fadt->flags & ACPI_HW_REDUCED_ACPI)) {
        print(console, "[acpi discovery] non-reduced ACPI unsupported\n");
        return 0;
    }
    status = uacpi_namespace_load();
    if (status != UACPI_STATUS_OK) {
        print_hex_labeled(console, "ACPI load:", status);
        return 0;
    }
    status = uacpi_find_devices("ACPI0013", probe_ged, 0);
    if (status != UACPI_STATUS_OK) {
        print_hex_labeled(console, "ACPI find:", status);
        return 0;
    }
    print_hex_labeled(console, "GED count:", g_ged.device_count);
    print_hex_labeled(console, "GED regions:", g_ged.region_count);
    print_hex_labeled(console, "GED IRQs:", g_ged.interrupt_count);
    print_hex_labeled(console, "Discovery denied:", g_denied);
    return !g_denied && g_ged.device_count == 1 && g_ged.region_count == 1 &&
           g_ged.interrupt_count == 1 && g_ged.triggering == UACPI_TRIGGERING_EDGE;
}

/* Discover one ACPI event source. The kernel controls access to its resources. */
void horizon_discover_acpi(EFI_BOOT_SERVICES *bs, EFI_TEXT_OUT *console, const void *catalog, unsigned int size,
                           KBootParameters *params) {
    g_bs = bs;
    g_console = console;
    g_denied = 0;
    g_ged = (GedDiscovery){0};
    g_allocations = 0;

    void *xsdt = 0;
    if (bs->AllocatePool(EfiLoaderData, HZ_ACPI_CATALOG_CAPACITY, &xsdt) != EFI_SUCCESS) {
        print(console, "[acpi discovery] no root storage\n");
        return;
    }
    if (!psc_acpi_table_view_init(&g_view, catalog, size, xsdt, HZ_ACPI_CATALOG_CAPACITY)) {
        print(console, "[acpi discovery] invalid catalog\n");
        goto out;
    }
    int discovered = discover_ged(console);
    if (!discovered && !g_denied) {
        GpioDiscovery gpio = {0};
        if (uacpi_find_devices(PL061_ACPI_ID, probe_pl061, &gpio) == UACPI_STATUS_OK && gpio.count == 1) {
            g_ged.region_base = gpio.resources.base;
            g_ged.region_size = gpio.resources.size;
            g_ged.interrupt = gpio.resources.irq;
            g_ged.triggering = UACPI_TRIGGERING_LEVEL;
            g_ged.polarity = UACPI_POLARITY_ACTIVE_HIGH;
            g_ged.sharing = UACPI_EXCLUSIVE;
            discovered = 1;
        }
    }
    uacpi_state_reset();
    print_hex_labeled(console, "Discovery allocs:", g_allocations);
#ifdef HORIZON_ACPI_PROBE_TEST_CONFLICT
    /* Test only: a region overlapping the kernel's GIC must never be handed off. */
    g_ged.region_base = params->gic_distributor_base;
#endif
    if (discovered && !g_denied && !g_allocations && candidate_is_safe(bs, params)) {
        params->ged_region_base = g_ged.region_base;
        params->ged_region_size = g_ged.region_size;
        params->ged_interrupt = g_ged.interrupt;
        params->ged_triggering = g_ged.triggering;
        params->ged_polarity = g_ged.polarity;
        params->ged_sharing = g_ged.sharing;
        params->ged_magic = HORIZON_BOOT_GED_MAGIC;
        print(console, g_ged.triggering == UACPI_TRIGGERING_LEVEL
                           ? "[acpi discovery] PL061 handoff prepared\n"
                           : "[acpi discovery] GED handoff prepared\n");
    } else {
        print(console, "[acpi discovery] GED handoff unavailable\n");
    }
out:
    ((EFI_STATUS(*)(void *))bs->FreePool)(xsdt);
}
