#include "acpi_catalog.h"
#include "acpi_defs.h"

enum {
    FADT_DSDT_OFFSET = 40,
    FADT_X_DSDT_OFFSET = 140,
};

/* Only memory that UEFI identifies as RAM can hold a table. */
static int is_acpi_table_memory(unsigned int type) {
    return type == EfiACPIReclaimMemory || type == EfiACPIMemoryNVS || type == EfiBootServicesData ||
           type == EfiRuntimeServicesData || type == EfiLoaderData || type == EfiConventionalMemory;
}

typedef struct {
    const unsigned char *map;
    ULL size;
    ULL stride;
} MemoryMap;

static int range_is_in_ram(const MemoryMap *map, ULL base, ULL size) {
    if (!size || base + size < base) {
        return 0;
    }
    const ULL end = base + size;

    /* Advance across adjacent RAM descriptors until the whole range is covered. */
    while (base < end) {
        ULL next = base;
        for (ULL offset = 0; offset + sizeof(EFI_MEMORY_DESCRIPTOR) <= map->size; offset += map->stride) {
            const EFI_MEMORY_DESCRIPTOR *descriptor = (const void *)(map->map + offset);
            if (!is_acpi_table_memory(descriptor->Type) || descriptor->NumberOfPages > (~0ULL >> 12)) {
                continue;
            }
            ULL length = descriptor->NumberOfPages << 12;
            if (descriptor->PhysicalStart + length < descriptor->PhysicalStart) {
                continue;
            }
            ULL limit = descriptor->PhysicalStart + length;
            if (descriptor->PhysicalStart <= base && limit > next) {
                next = limit;
            }
        }
        if (next == base) {
            return 0;
        }
        base = next;
    }
    return 1;
}

static int checksum_is_valid(const void *data, unsigned int size) {
    const unsigned char *p = data;
    unsigned char sum = 0;
    for (unsigned int i = 0; i < size; ++i) {
        sum += p[i];
    }
    return sum == 0;
}

static ULL read_le64(const void *ptr) {
    const unsigned char *p = ptr;
    ULL v = 0;
    for (unsigned int i = 0; i < 8; ++i) {
        v |= (ULL)p[i] << (8 * i);
    }
    return v;
}

static unsigned int read_le32(const void *ptr) {
    const unsigned char *p = ptr;
    unsigned int v = 0;
    for (unsigned int i = 0; i < 4; ++i) {
        v |= (unsigned int)p[i] << (8 * i);
    }
    return v;
}

static int signature_matches(const char *a, const char *b, unsigned int n) {
    for (unsigned int i = 0; i < n; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static int append_table(const MemoryMap *map, HzAcpiCatalog *catalog, ULL address) {
    if (!range_is_in_ram(map, address, sizeof(ACPI_TABLE_HEADER))) {
        return 0;
    }
    const ACPI_TABLE_HEADER *table = (const void *)address;
    unsigned int length = table->length;
    if (length < sizeof(*table) || length > HZ_ACPI_CATALOG_CAPACITY || !range_is_in_ram(map, address, length) ||
        !checksum_is_valid(table, length)) {
        return 0;
    }
    for (unsigned int offset = sizeof(*catalog); offset < catalog->size;) {
        const HzAcpiCatalogEntry *existing = (const void *)((const char *)catalog + offset);
        if (existing->original_address == address) {
            return 1;
        }
        offset += sizeof(*existing) + ((existing->size + 7u) & ~7u);
    }
    unsigned int rounded = (length + 7u) & ~7u;
    if (rounded > HZ_ACPI_CATALOG_CAPACITY - sizeof(HzAcpiCatalogEntry) ||
        catalog->size > HZ_ACPI_CATALOG_CAPACITY - sizeof(HzAcpiCatalogEntry) - rounded) {
        return 0;
    }
    HzAcpiCatalogEntry *entry = (void *)((char *)catalog + catalog->size);
    entry->original_address = address;
    entry->size = length;
    entry->reserved = 0;
    unsigned char *destination_bytes = (void *)(entry + 1);
    const unsigned char *source_bytes = (const void *)table;
    for (unsigned int i = 0; i < rounded; ++i) {
        destination_bytes[i] = i < length ? source_bytes[i] : 0;
    }
    catalog->size += sizeof(*entry) + rounded;
    ++catalog->count;
    return 1;
}

static const ACPI_TABLE_HEADER *find_xsdt(const MemoryMap *map, const void *rsdp_ptr) {
    ULL rsdp_addr = (ULL)rsdp_ptr;
    if (!range_is_in_ram(map, rsdp_addr, sizeof(ACPI_RSDP))) {
        return 0;
    }
    const ACPI_RSDP *rsdp = rsdp_ptr;
    if (!signature_matches(rsdp->signature, "RSD PTR ", 8) || rsdp->revision < 2 || rsdp->length < sizeof(*rsdp) ||
        rsdp->length > 4096 || !range_is_in_ram(map, rsdp_addr, rsdp->length) || !checksum_is_valid(rsdp, 20) ||
        !checksum_is_valid(rsdp, rsdp->length)) {
        return 0;
    }

    ULL xsdt_addr = rsdp->xsdt_address;
    if (!range_is_in_ram(map, xsdt_addr, sizeof(ACPI_TABLE_HEADER))) {
        return 0;
    }
    const ACPI_TABLE_HEADER *xsdt = (const void *)xsdt_addr;
    if (!signature_matches(xsdt->signature, "XSDT", 4) || xsdt->length < sizeof(*xsdt) ||
        xsdt->length > HZ_ACPI_CATALOG_CAPACITY || (xsdt->length - sizeof(*xsdt)) % 8 ||
        !range_is_in_ram(map, xsdt_addr, xsdt->length) || !checksum_is_valid(xsdt, xsdt->length)) {
        return 0;
    }
    return xsdt;
}

static unsigned int copy_xsdt_tables(const MemoryMap *map, const ACPI_TABLE_HEADER *xsdt, HzAcpiCatalog *catalog) {
    catalog->magic = HZ_ACPI_CATALOG_MAGIC;
    catalog->size = sizeof(*catalog);
    catalog->count = 0;
    catalog->reserved = 0;
    ULL dsdt = 0;
    for (unsigned int offset = sizeof(*xsdt); offset < xsdt->length; offset += 8) {
        ULL addr = read_le64((const char *)xsdt + offset);
        if (!append_table(map, catalog, addr)) {
            return 0;
        }
        const ACPI_TABLE_HEADER *table = (const void *)addr;
        if (signature_matches(table->signature, "FACP", 4)) {
            if (table->length >= FADT_X_DSDT_OFFSET + sizeof(ULL)) {
                dsdt = read_le64((const char *)table + FADT_X_DSDT_OFFSET);
            }
            if (!dsdt && table->length >= FADT_DSDT_OFFSET + sizeof(unsigned int)) {
                dsdt = read_le32((const char *)table + FADT_DSDT_OFFSET);
            }
        }
    }
    if (!dsdt || !range_is_in_ram(map, dsdt, sizeof(ACPI_TABLE_HEADER)) ||
        !signature_matches(((const ACPI_TABLE_HEADER *)dsdt)->signature, "DSDT", 4) ||
        !append_table(map, catalog, dsdt)) {
        return 0;
    }
    return catalog->size;
}

unsigned int build_acpi_catalog(EFI_BOOT_SERVICES *bs, const void *rsdp_ptr, void *destination) {
    ULL size = 0;
    ULL key = 0;
    ULL stride = 0;
    unsigned int version = 0;
    bs->GetMemoryMap(&size, 0, &key, &stride, &version);
    if (stride < sizeof(EFI_MEMORY_DESCRIPTOR) || stride > ~0ULL / 8 || size > ~0ULL - 8 * stride) {
        return 0;
    }
    size += 8 * stride;
    void *buffer = 0;
    if (bs->AllocatePool(EfiLoaderData, size, &buffer) != EFI_SUCCESS) {
        return 0;
    }
    unsigned int result = 0;
    if (bs->GetMemoryMap(&size, buffer, &key, &stride, &version) != EFI_SUCCESS ||
        stride < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        goto done;
    }
    MemoryMap map = {buffer, size, stride};
    const ACPI_TABLE_HEADER *xsdt = find_xsdt(&map, rsdp_ptr);
    if (xsdt) {
        result = copy_xsdt_tables(&map, xsdt, destination);
    }

done:
    ((EFI_STATUS(*)(void *))bs->FreePool)(buffer);
    return result;
}
