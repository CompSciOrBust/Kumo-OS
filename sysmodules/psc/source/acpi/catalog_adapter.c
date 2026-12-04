#include "catalog_adapter.h"
#if !__STDC_HOSTED__
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
#else
#include <string.h>
#endif

#define MAGIC 0x31434148u
#define HEADER_SIZE 16u
#define ENTRY_SIZE 16u
#define SDT_HEADER_SIZE 36u
#define CAPACITY 0x80000u

enum {
    FADT_DSDT_OFFSET = 40,
    FADT_X_DSDT_OFFSET = 140,
};
static uint32_t read32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t read64(const uint8_t *p) { return (uint64_t)read32(p) | (uint64_t)read32(p + 4) << 32; }

static void write32(uint8_t *p, uint32_t view) {
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = (uint8_t)(view >> (i * 8));
    }
}

static void write64(uint8_t *p, uint64_t view) {
    for (unsigned i = 0; i < 8; ++i) {
        p[i] = (uint8_t)(view >> (i * 8));
    }
}

static int valid_sum(const uint8_t *p, size_t length) {
    uint8_t sum = 0;
    for (size_t i = 0; i < length; ++i) {
        sum += p[i];
    }
    return sum == 0;
}

static void make_sum(uint8_t *p, size_t length, size_t offset) {
    uint8_t sum = 0;
    p[offset] = 0;
    for (size_t i = 0; i < length; ++i) {
        sum += p[i];
    }
    p[offset] = (uint8_t)-sum;
}

static int overlaps(uint64_t a, uint64_t length, uint64_t b, uint64_t blen) { return a < b + blen && b < a + length; }

static void write_xsdt_header(uint8_t *root, size_t root_len) {
    memset(root, 0, SDT_HEADER_SIZE);
    memcpy(root, "XSDT", 4);
    write32(root + 4, (uint32_t)root_len);
    root[8] = 1;
    memcpy(root + 10, "HORIZN", 6);
    memcpy(root + 16, "HZACPIC ", 8);
    make_sum(root, root_len, 9);
}

static void write_rsdp(uint8_t *rsdp, size_t size) {
    memcpy(rsdp, "RSD PTR ", 8);
    memcpy(rsdp + 9, "HORIZN", 6);
    rsdp[15] = 2;
    write32(rsdp + 20, size);
    write64(rsdp + 24, PSC_ACPI_XSDT_ADDRESS);
    make_sum(rsdp, 20, 8);
    make_sum(rsdp, size, 32);
}

int psc_acpi_table_view_init(PscAcpiTableView *view, const void *data, size_t size, void *xsdt, size_t capacity) {
    if (!view || !data || !xsdt || capacity > CAPACITY) {
        return 0;
    }
    const uintptr_t catalog_start = (uintptr_t)data;
    const uintptr_t root_start = (uintptr_t)xsdt;
    if (size > UINTPTR_MAX - catalog_start || capacity > UINTPTR_MAX - root_start ||
        (catalog_start < root_start + capacity && root_start < catalog_start + size)) {
        return 0;
    }
    memset(view, 0, sizeof(*view));
    const uint8_t *catalog = data;
    if (size < HEADER_SIZE || size > CAPACITY || read32(catalog) != MAGIC || read32(catalog + 4) != size ||
        read32(catalog + 12)) {
        return 0;
    }
    uint32_t count = read32(catalog + 8);
    if (count > (size - HEADER_SIZE) / (ENTRY_SIZE + SDT_HEADER_SIZE) || capacity < SDT_HEADER_SIZE ||
        count > (capacity - SDT_HEADER_SIZE) / 8) {
        return 0;
    }
    uint8_t *root = xsdt;
    size_t entry_offset = HEADER_SIZE;
    size_t root_len = SDT_HEADER_SIZE;
    uint64_t dsdt_addr = 0;
    uint64_t fadt_dsdt = 0;
    unsigned dsdt_count = 0;
    unsigned fadt_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (entry_offset > size || ENTRY_SIZE > size - entry_offset) {
            return 0;
        }
        uint64_t address = read64(catalog + entry_offset);
        uint32_t length = read32(catalog + entry_offset + 8);
        if (read32(catalog + entry_offset + 12) || length < SDT_HEADER_SIZE || length > CAPACITY ||
            address > UINT64_MAX - length) {
            return 0;
        }
        size_t padded = ((size_t)length + 7) & ~(size_t)7;
        if (padded > size - entry_offset - ENTRY_SIZE) {
            return 0;
        }
        const uint8_t *table = catalog + entry_offset + ENTRY_SIZE;
        if (read32(table + 4) != length || !valid_sum(table, length) ||
            overlaps(address, length, PSC_ACPI_RSDP_ADDRESS, sizeof(view->rsdp)) ||
            overlaps(address, length, PSC_ACPI_XSDT_ADDRESS, capacity)) {
            return 0;
        }
        /* Reject ambiguous physical mappings, including duplicate addresses. */
        size_t prior_offset = HEADER_SIZE;
        for (uint32_t j = 0; j < i; ++j) {
            uint32_t prior_length = read32(catalog + prior_offset + 8);
            uint64_t prior_address = read64(catalog + prior_offset);
            if (overlaps(address, length, prior_address, prior_length)) {
                return 0;
            }
            prior_offset += ENTRY_SIZE + (((size_t)prior_length + 7) & ~(size_t)7);
        }
        if (!memcmp(table, "DSDT", 4)) {
            ++dsdt_count;
            dsdt_addr = address;
        } else {
            write64(root + root_len, address);
            root_len += 8;
            if (!memcmp(table, "FACP", 4)) {
                ++fadt_count;
                if (length >= FADT_X_DSDT_OFFSET + sizeof(uint64_t)) {
                    fadt_dsdt = read64(table + FADT_X_DSDT_OFFSET);
                }
                if (!fadt_dsdt && length >= FADT_DSDT_OFFSET + sizeof(uint32_t)) {
                    fadt_dsdt = read32(table + FADT_DSDT_OFFSET);
                }
            }
        }
        entry_offset += ENTRY_SIZE + padded;
    }
    if (entry_offset != size || dsdt_count != 1 || fadt_count != 1 || fadt_dsdt != dsdt_addr) {
        return 0;
    }
    write_xsdt_header(root, root_len);
    write_rsdp(view->rsdp, sizeof(view->rsdp));

    view->catalog = data;
    view->catalog_size = size;
    view->xsdt = xsdt;
    view->xsdt_size = root_len;
    return 1;
}

static const void *within(const uint8_t *p, size_t size, uint64_t base, uint64_t address, size_t length) {
    if (address < base || address - base > size || length > size - (size_t)(address - base)) {
        return NULL;
    }
    return p + (size_t)(address - base);
}

const void *psc_acpi_table_view_map(const PscAcpiTableView *view, uint64_t address, size_t length) {
    if (!view || !view->catalog || !length) {
        return NULL;
    }
    const void *mapped = within(view->rsdp, sizeof(view->rsdp), PSC_ACPI_RSDP_ADDRESS, address, length);
    if (mapped) {
        return mapped;
    }
    mapped = within(view->xsdt, view->xsdt_size, PSC_ACPI_XSDT_ADDRESS, address, length);
    if (mapped) {
        return mapped;
    }
    size_t entry_offset = HEADER_SIZE;
    while (entry_offset < view->catalog_size) {
        uint64_t base = read64(view->catalog + entry_offset);
        uint32_t size = read32(view->catalog + entry_offset + 8);
        mapped = within(view->catalog + entry_offset + ENTRY_SIZE, size, base, address, length);
        if (mapped) {
            return mapped;
        }
        entry_offset += ENTRY_SIZE + (((size_t)size + 7) & ~(size_t)7);
    }
    return NULL;
}
