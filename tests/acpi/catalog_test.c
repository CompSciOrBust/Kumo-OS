#include "../../bootloader/acpi_catalog.h"
#include "../../bootloader/acpi_defs.h"
#include "../../sysmodules/psc/source/acpi/catalog_adapter.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifdef TEST_UACPI
#include <uacpi/uacpi.h>
#include <uacpi/tables.h>
static PscAcpiTableView *active_view;
uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out) {
    *out = PSC_ACPI_RSDP_ADDRESS;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    const void *p = psc_acpi_table_view_map(active_view, addr, len);
    return p ? (void *)p : UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *p, uacpi_size len) {
    (void)p;
    (void)len;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *message) {
    (void)level;
    (void)message;
}
#endif

enum {
    FIXTURE_PAGE_SIZE = 4096,
    XSDT_OFFSET = 128,
    FADT_OFFSET = 512,
    DSDT_OFFSET = 1024,
    FIRST_SSDT_OFFSET = 1280,
    SECOND_SSDT_OFFSET = 1536,
    FADT_X_DSDT_OFFSET = 140,
    FADT_LENGTH = FADT_X_DSDT_OFFSET + sizeof(ULL),
    SDT_CHECKSUM_OFFSET = 9,
    SDT_HEADER_SIZE = sizeof(ACPI_TABLE_HEADER),
    XSDT_FIRST_ENTRY = XSDT_OFFSET + SDT_HEADER_SIZE,
    XSDT_LENGTH = SDT_HEADER_SIZE + 4 * sizeof(ULL),
    RSDP_LEGACY_SIZE = 20,
    RSDP_LEGACY_CHECKSUM_OFFSET = 8,
    RSDP_EXTENDED_CHECKSUM_OFFSET = 32,
};

static unsigned char fixture[FIXTURE_PAGE_SIZE] __attribute__((aligned(FIXTURE_PAGE_SIZE)));
static unsigned char output[HZ_ACPI_CATALOG_CAPACITY];
static EFI_STATUS alloc_pool(ULL type, ULL size, void **p) {
    (void)type;
    *p = malloc(size);
    return *p ? EFI_SUCCESS : 1;
}

static EFI_STATUS free_pool(void *p) {
    free(p);
    return 0;
}

static EFI_STATUS memory_map(ULL *size, void *map, ULL *key, ULL *stride, unsigned int *version) {
    *key = 0;
    *stride = sizeof(EFI_MEMORY_DESCRIPTOR);
    *version = 1;
    if (!map || *size < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        *size = sizeof(EFI_MEMORY_DESCRIPTOR);
        return 1;
    }
    EFI_MEMORY_DESCRIPTOR d = {.Type = EfiACPIReclaimMemory, .PhysicalStart = (ULL)fixture, .NumberOfPages = 1};
    memcpy(map, &d, sizeof(d));
    *size = sizeof(d);
    return EFI_SUCCESS;
}

static void write_le64(void *destination, ULL value) {
    unsigned char *bytes = destination;
    for (size_t i = 0; i < sizeof(value); ++i) {
        bytes[i] = value >> (i * 8);
    }
}

static void fix_sum(void *ptr, size_t len, size_t index) {
    unsigned char *p = ptr;
    unsigned char sum = 0;
    p[index] = 0;
    for (size_t i = 0; i < len; ++i) {
        sum += p[i];
    }
    p[index] = (unsigned char)-sum;
}

static void make_table(unsigned char *p, const char *signature, unsigned int length) {
    ACPI_TABLE_HEADER *h = (void *)p;
    memcpy(h->signature, signature, 4);
    h->length = length;
    fix_sum(p, length, SDT_CHECKSUM_OFFSET);
}

static void setup_firmware_tables(void) {
    memset(fixture, 0, sizeof(fixture));
    ACPI_RSDP *rsdp = (void *)fixture;
    memcpy(rsdp->signature, "RSD PTR ", 8);
    rsdp->revision = 2;
    rsdp->length = sizeof(*rsdp);
    rsdp->xsdt_address = (ULL)(fixture + XSDT_OFFSET);
    make_table(fixture + FADT_OFFSET, "FACP", FADT_LENGTH);
    write_le64(fixture + FADT_OFFSET + FADT_X_DSDT_OFFSET, (ULL)(fixture + DSDT_OFFSET));
    fix_sum(fixture + FADT_OFFSET, FADT_LENGTH, SDT_CHECKSUM_OFFSET);
    make_table(fixture + DSDT_OFFSET, "DSDT", SDT_HEADER_SIZE);
    make_table(fixture + FIRST_SSDT_OFFSET, "SSDT", SDT_HEADER_SIZE);
    make_table(fixture + SECOND_SSDT_OFFSET, "SSDT", SDT_HEADER_SIZE);
    make_table(fixture + XSDT_OFFSET, "XSDT", XSDT_LENGTH);
    write_le64(fixture + XSDT_FIRST_ENTRY, (ULL)(fixture + FADT_OFFSET));
    write_le64(fixture + XSDT_FIRST_ENTRY + sizeof(ULL), (ULL)(fixture + FIRST_SSDT_OFFSET));
    write_le64(fixture + XSDT_FIRST_ENTRY + 2 * sizeof(ULL), (ULL)(fixture + SECOND_SSDT_OFFSET));
    /* A second reference to the first SSDT should be deduplicated. */
    write_le64(fixture + XSDT_FIRST_ENTRY + 3 * sizeof(ULL), (ULL)(fixture + FIRST_SSDT_OFFSET));
    fix_sum(fixture + XSDT_OFFSET, XSDT_LENGTH, SDT_CHECKSUM_OFFSET);
    fix_sum(rsdp, RSDP_LEGACY_SIZE, RSDP_LEGACY_CHECKSUM_OFFSET);
    fix_sum(rsdp, sizeof(*rsdp), RSDP_EXTENDED_CHECKSUM_OFFSET);
}

int main(void) {
    EFI_BOOT_SERVICES bs = {0};
    bs.GetMemoryMap = memory_map;
    bs.AllocatePool = alloc_pool;
    bs.FreePool = (void *)free_pool;
    setup_firmware_tables();
    unsigned int size = build_acpi_catalog(&bs, fixture, output);
    assert(size && ((HzAcpiCatalog *)output)->count == 4);
    unsigned char xsdt[256];
    PscAcpiTableView view;
    assert(psc_acpi_table_view_init(&view, output, size, xsdt, sizeof(xsdt)));
    assert(view.xsdt_size == SDT_HEADER_SIZE + 3 * sizeof(ULL)); /* FADT and two distinct SSDTs. */
#ifdef TEST_UACPI
    active_view = &view;
    unsigned char scratch[4096];
    assert(uacpi_setup_early_table_access(scratch, sizeof(scratch)) == UACPI_STATUS_OK);
    uacpi_table utable;
    assert(uacpi_table_find_by_signature("DSDT", &utable) == UACPI_STATUS_OK);
    assert(!memcmp(utable.ptr, "DSDT", 4));
    assert(uacpi_table_unref(&utable) == UACPI_STATUS_OK);
    assert(uacpi_table_find_nth_by_signature("SSDT", 1, &utable) == UACPI_STATUS_OK);
    assert(uacpi_table_unref(&utable) == UACPI_STATUS_OK);
#endif
    const ACPI_RSDP *mapped_rsdp = psc_acpi_table_view_map(&view, PSC_ACPI_RSDP_ADDRESS, sizeof(ACPI_RSDP));
    assert(mapped_rsdp && mapped_rsdp->xsdt_address == PSC_ACPI_XSDT_ADDRESS);
    const ACPI_TABLE_HEADER *mapped_dsdt =
        psc_acpi_table_view_map(&view, (ULL)(fixture + DSDT_OFFSET), SDT_HEADER_SIZE);
    assert(mapped_dsdt && !memcmp(mapped_dsdt->signature, "DSDT", 4));
    assert(!psc_acpi_table_view_map(&view, (ULL)(fixture + DSDT_OFFSET), SDT_HEADER_SIZE + 1));
    assert(!psc_acpi_table_view_map(&view, PSC_ACPI_XSDT_ADDRESS, sizeof(xsdt)));
    output[size - 8] ^= 1;
    assert(!psc_acpi_table_view_init(&view, output, size, xsdt, sizeof(xsdt)));
    output[size - 8] ^= 1;
    assert(!psc_acpi_table_view_init(&view, output, size - 1, xsdt, sizeof(xsdt)));
    fixture[DSDT_OFFSET + SDT_CHECKSUM_OFFSET]++;
    assert(!build_acpi_catalog(&bs, fixture, output));
    setup_firmware_tables();
    write_le64(fixture + XSDT_FIRST_ENTRY, (ULL)(fixture + FIXTURE_PAGE_SIZE - 6));
    fix_sum(fixture + XSDT_OFFSET, XSDT_LENGTH, SDT_CHECKSUM_OFFSET);
    assert(!build_acpi_catalog(&bs, fixture, output));
    setup_firmware_tables();
    ((ACPI_TABLE_HEADER *)(fixture + FIRST_SSDT_OFFSET))->length = 0xffffffff;
    assert(!build_acpi_catalog(&bs, fixture, output));
    puts("ACPI catalog fixtures passed");
}
