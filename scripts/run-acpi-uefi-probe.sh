#!/bin/sh
# Experimental, read-only discovery. This does not replace the normal boot image.
set -eu
cd "$(dirname "$0")/.."

: "${OVMF:?set OVMF to the AArch64 UEFI firmware file}"
: "${CC:=clang}" "${LINK:=lld-link}"
if [ ! -f "$OVMF" ] || [ ! -f build/kernel.bin ]; then
    echo 'missing firmware or build/kernel.bin' >&2
    exit 1
fi

conflict_test=${PROBE_TEST_CONFLICT:-0}
permission_test=${PROBE_TEST_PSC:-0}
work=$(mktemp -d "${TMPDIR:-/tmp}/horizon-acpi-uefi.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
flags='--target=aarch64-unknown-windows -ffreestanding'
probe_test_flag=
if [ "$conflict_test" = 1 ]; then
    probe_test_flag=-DHORIZON_ACPI_PROBE_TEST_CONFLICT
fi

uacpi_flags='-DUACPI_REDUCED_HARDWARE -DUACPI_NATIVE_MMIO -Ivendor/uacpi/include'
$CC $flags -Ibootloader -c bootloader/efi_boot.c -o "$work/efi_boot.o"
$CC $flags -c bootloader/kip.c -o "$work/kip.o"
$CC $flags -c bootloader/acpi_catalog.c -o "$work/acpi_catalog.o"
$CC $flags -c bootloader/acpi_uefi_memory.c -o "$work/memory.o"
$CC $flags -c sysmodules/psc/source/acpi/catalog_adapter.c -o "$work/catalog_adapter.o"
$CC $flags $probe_test_flag $uacpi_flags -Ibootloader -Isysmodules/psc/source/acpi \
    -c bootloader/acpi_uefi_discovery.c -o "$work/probe.o"
for src in vendor/uacpi/source/*.c; do
    name=$(basename "$src" .c)
    $CC $flags $uacpi_flags -c "$src" -o "$work/uacpi_$name.o"
done

mkdir -p "$work/root/EFI/BOOT"
$LINK /subsystem:efi_application /entry:efi_main /dynamicbase "$work"/*.o /out:"$work/root/EFI/BOOT/BOOTAA64.EFI"
cp build/kernel.bin "$work/root/kernel.bin"

if [ "$permission_test" = 1 ]; then
    mkdir -p "$work/root/kips"
    for kip in vendor/atmosphere/stratosphere/sm/out/nintendo_nx_arm64_armv8a/release/sm.kip \
        vendor/atmosphere/stratosphere/pm/out/nintendo_nx_arm64_armv8a/release/pm.kip \
        "${PSC_KIP:-sysmodules/psc/out/nintendo_nx_arm64_armv8a/release/psc.kip}" \
        sysmodules/tests/psc_test/out/nintendo_nx_arm64_armv8a/release/psc_test.kip; do
        if [ ! -f "$kip" ]; then
            echo "missing $kip" >&2
            exit 1
        fi
        cp "$kip" "$work/root/kips/"
    done
fi
scripts/hzdisk.py create "$work/boot.img" --size 96M --layout 'ESP:rest:esp' >/dev/null
scripts/hzdisk.py put "$work/boot.img" ESP "$work/root" / >/dev/null

python3 - "$work" "$OVMF" "$conflict_test" "$permission_test" <<'PYTHON'
from pathlib import Path
import subprocess
import sys

DISCOVERY_MARKERS = (
    'GED irq:   0x0000000000000029',
    'GED region:0x0000000009080000',
    'GED length:0x0000000000000004',
    'GED count: 0x0000000000000001',
    'Discovery denied:0x0000000000000000',
    'Discovery allocs:0x0000000000000000',
    'Kernel Memory Usage:',
)
PERMISSION_MARKERS = (
    '[psc_test] PASS: firmware GED candidate available to userland',
    '[psc_test] PASS: non-PSC process cannot create ACPI IO pool',
    '[psc_test] PASS: non-PSC process cannot bind GED interrupt',
    '[psc] ACPI permission probe: PASS',
)
LOG_PREFIXES = (
    'GED ', 'Discovery ', '[acpi discovery]', 'ACPI init:', 'ACPI load:',
    'ACPI find:', 'ACPI GED candidate:', '[psc_test] PASS: firmware GED',
    '[psc_test] PASS: non-PSC process', '[psc] ACPI permission probe:',
    '[psc] ACPI GED unavailable',
)


def capture_boot_log(image, firmware, timeout):
    command = [
        'qemu-system-aarch64', '-machine', 'virt,gic-version=3',
        '-cpu', 'cortex-a57', '-smp', '4', '-m', '4G', '-bios', firmware,
        '-drive', f'file={image},format=raw,if=virtio',
        '-nic', 'none', '-display', 'none', '-serial', 'stdio',
    ]
    try:
        result = subprocess.run(
            command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
        )
        data = result.stdout
    except subprocess.TimeoutExpired as exc:
        data = exc.stdout or b''
    return data.decode('utf-8', errors='replace').replace('\r', '')


def check_probe(output, conflict_test, permission_test):
    required = list(DISCOVERY_MARKERS)
    if conflict_test:
        required.append('[acpi discovery] GED handoff unavailable')
        if 'ACPI GED candidate:' in output:
            raise RuntimeError('Kernel accepted a GIC-overlapping candidate')
        if permission_test:
            required.append('[psc] ACPI GED unavailable')
    else:
        required.extend((
            '[acpi discovery] GED handoff prepared',
            'ACPI GED candidate: region=9080000 size=4 irq=41',
        ))
        if permission_test:
            required.extend(PERMISSION_MARKERS)

    missing = [marker for marker in required if marker not in output]
    if missing:
        raise RuntimeError('missing ' + ', '.join(missing))


work_dir, firmware, conflict_flag, permission_flag = sys.argv[1:]
conflict_test = conflict_flag == '1'
permission_test = permission_flag == '1'
log = capture_boot_log(Path(work_dir) / 'boot.img', firmware, timeout=70 if permission_test else 25)
for line in log.splitlines():
    if line.startswith(LOG_PREFIXES):
        print(line)

try:
    check_probe(log, conflict_test, permission_test)
except RuntimeError as exc:
    print(f'Probe failed: {exc}', file=sys.stderr)
    print(log[-4000:], file=sys.stderr)
    sys.exit(1)
print('UEFI ACPI probe passed')
PYTHON
