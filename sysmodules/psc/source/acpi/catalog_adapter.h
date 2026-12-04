#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* A private table-only physical address view for an AML interpreter.
 * The caller owns catalog and xsdt until the interpreter is torn down. */
typedef struct {
    const uint8_t *catalog;
    size_t catalog_size;
    uint8_t rsdp[36];
    uint8_t *xsdt;
    size_t xsdt_size;
} PscAcpiTableView;

#define PSC_ACPI_RSDP_ADDRESS UINT64_C(0xffffffff00000000)
#define PSC_ACPI_XSDT_ADDRESS UINT64_C(0xffffffff00100000)

/* xsdt_capacity must hold 36 + 8 * the catalog's table count. */
int psc_acpi_table_view_init(PscAcpiTableView *view, const void *catalog,
                             size_t catalog_size, void *xsdt, size_t xsdt_capacity);
/* Resolves only copied ACPI tables and synthetic roots, never live MMIO/NVS. */
const void *psc_acpi_table_view_map(const PscAcpiTableView *view, uint64_t address, size_t length);

#ifdef __cplusplus
}
#endif
