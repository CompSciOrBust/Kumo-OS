#pragma once
#include <switch.h>
#include <cstddef>
#include <cstring>

namespace kumo::platform {
    /* Immutable boot-time table catalog. Embedded firmware addresses are historical;
       live operation regions and ACPI NVS are not provided by this interface. */
    constexpr u64 AcpiCatalogCall = 0xC300F001;
    constexpr u32 AcpiCatalogMagic = 0x31434148;

    struct AcpiCatalogHeader {
        u32 magic;
        u32 size;
        u32 count;
        u32 reserved;
    };

    struct AcpiCatalogEntry {
        u64 original_address;
        u32 size;
        u32 reserved;
    };

    /* Query total size with length zero. Each call may retrieve at most 48 bytes. */
    inline bool ReadAcpiCatalog(u64 offset, void *output, size_t length, u64 *total_size) {
        if (length > 48 || (length && !output)) {
            return false;
        }
        SecmonArgs args = {};
        args.X[0] = AcpiCatalogCall;
        args.X[1] = offset;
        args.X[2] = length;
        svcCallSecureMonitor(&args);
        if (args.X[0] != 0) {
            return false;
        }
        if (total_size) {
            *total_size = args.X[1];
        }
        if (length) {
            std::memcpy(output, &args.X[2], length);
        }
        return true;
    }
    /* Bootloader-validated candidate; this does not grant hardware access.
       The initial handoff accepts only exclusive, edge-triggered, active-high IRQs. */
    struct AcpiGedCandidate {
        u64 physical_address;
        u64 size;
        u32 interrupt;
    };

    inline bool GetAcpiGedCandidate(AcpiGedCandidate *out) {
        if (!out) {
            return false;
        }
        constexpr u64 items[] = {0x485A0003, 0x485A0004, 0x485A0005};
        u64 values[3] = {};
        for (size_t i = 0; i < 3; ++i) {
            SecmonArgs args = {};
            args.X[0] = 0xC3000002;
            args.X[1] = items[i];
            svcCallSecureMonitor(&args);
            if (args.X[0] != 0) {
                return false;
            }
            values[i] = args.X[1];
        }
        if (!values[1] || values[2] > UINT32_MAX) {
            return false;
        }
        *out = {values[0], values[1], static_cast<u32>(values[2])};
        return true;
    }
} // namespace kumo::platform
