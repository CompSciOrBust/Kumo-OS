#pragma once
#include "efi_spec_defs.h"

/* Private loader-to-kernel format, little-endian. Entries are followed by bytes. */
#define HZ_ACPI_CATALOG_MAGIC 0x31434148u /* HAC1 */
#define HZ_ACPI_CATALOG_BASE 0x40001000ULL
#define HZ_ACPI_CATALOG_CAPACITY 0x80000u

typedef struct {
    unsigned int magic;
    unsigned int size;
    unsigned int count;
    unsigned int reserved;
} HzAcpiCatalog;

typedef struct {
    ULL original_address;
    unsigned int size;
    unsigned int reserved;
} HzAcpiCatalogEntry;

/* Returns the catalog size, or zero if any table cannot be safely copied. */
unsigned int build_acpi_catalog(EFI_BOOT_SERVICES *bs, const void *rsdp, void *destination);
