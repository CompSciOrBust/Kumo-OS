#!/usr/bin/env python3
"""Boot PSC and request a QEMU ACPI power-button event."""
import json
import os
from pathlib import Path
import shutil
import selectors
import subprocess
import sys
import tempfile
import time

BOOTLOADER = Path('build/BOOTAA64.EFI')
KERNEL = Path('build/kernel.bin')
READY_MARKERS = ('[psc] ACPI GED ready:', '[acpi_fixture] ready')
SHUTDOWN_MARKERS = (
    '[psc] ACPI power button received;',
    '[psc] dispatching ShutdownReady',
    '[acpi_fixture] shutdown requested',
    'acknowledged ShutdownReady',
    '[psc] reached ShutdownReady',
    '[psc] ACPI shutdown: invoking firmware power-off',
)
QMP_TIMEOUT = 5


def make_boot_image(work, os_image, kips):
    image = work / 'boot.img'
    if os_image:
        shutil.copyfile(os_image, image)
        return image

    files = work / 'root'
    efi_dir = files / 'EFI/BOOT'
    kip_dir = files / 'kips'
    efi_dir.mkdir(parents=True)
    kip_dir.mkdir()
    shutil.copy(BOOTLOADER, efi_dir)
    shutil.copy(KERNEL, files)
    for kip in kips:
        shutil.copy(kip, kip_dir)

    subprocess.run(
        ['scripts/hzdisk.py', 'create', str(image), '--size', '96M', '--layout', 'ESP:rest:esp'],
        check=True, stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        ['scripts/hzdisk.py', 'put', str(image), 'ESP', str(files), '/'],
        check=True, stdout=subprocess.DEVNULL,
    )
    return image


def wait_until_ready(process, log):
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        output = log.read_text(errors='replace') if log.exists() else ''
        if all(marker in output for marker in READY_MARKERS):
            return
        if process.poll() is not None:
            raise RuntimeError('QEMU exited before GED was ready')
        time.sleep(0.1)
    raise RuntimeError('GED did not become ready')


def request_powerdown(process):
    deadline = time.monotonic() + QMP_TIMEOUT
    pending = b''
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)

        def read_message():
            nonlocal pending
            while b'\n' not in pending:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not selector.select(remaining):
                    raise TimeoutError('QMP exchange timed out')
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    raise RuntimeError('QMP closed the connection')
                pending += chunk

            line, pending = pending.split(b'\n', 1)
            return json.loads(line)

        if 'QMP' not in read_message():
            raise RuntimeError('QMP greeting missing')

        for command in ('qmp_capabilities', 'system_powerdown'):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError('QMP exchange timed out')
            request = json.dumps({'execute': command}).encode() + b'\n'
            process.stdin.write(request)
            process.stdin.flush()
            while True:
                response = read_message()
                if 'event' in response:
                    continue
                if 'return' not in response:
                    raise RuntimeError(f'QMP {command} failed: {response}')
                break


def check_shutdown_log(log):
    output = log.read_text(errors='replace')
    expected = (*READY_MARKERS, *SHUTDOWN_MARKERS)
    for marker in expected:
        if marker not in output:
            raise RuntimeError(f'missing {marker}')

    order = [output.index(marker) for marker in SHUTDOWN_MARKERS]
    if order != sorted(order):
        raise RuntimeError('shutdown acknowledgement did not precede power-off')

    for line in output.splitlines():
        if any(marker in line for marker in expected):
            print(line)


def run_qemu(work, firmware, image, use_nvme):
    log = work / 'serial.log'
    error_log = work / 'qemu.err'
    if use_nvme:
        drive = [
            '-drive', f'file={image},format=raw,if=none,id=nvme0',
            '-device', 'nvme,drive=nvme0,serial=horizon0',
        ]
    else:
        drive = ['-drive', f'file={image},format=raw,if=virtio']

    command = [
        'qemu-system-aarch64', '-device', 'virtio-rng-pci',
        '-machine', 'virt,gic-version=3', '-cpu', 'cortex-a57', '-smp', '4', '-m', '4G',
        '-bios', firmware, *drive, '-nic', 'none', '-display', 'none',
        '-serial', f'file:{log}', '-qmp', 'stdio',
    ]
    with error_log.open('wb') as errors, subprocess.Popen(
        command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors,
    ) as process:
        try:
            wait_until_ready(process, log)
            request_powerdown(process)
            exit_code = process.wait(timeout=35)
            if exit_code != 0:
                raise RuntimeError(f'QEMU exited with status {exit_code}')
            check_shutdown_log(log)
        except (RuntimeError, OSError, ValueError, subprocess.TimeoutExpired):
            if log.exists():
                print(log.read_text(errors='replace')[-10000:], file=sys.stderr)
            print(error_log.read_text(errors='replace'), file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    os.chdir(Path(__file__).resolve().parent.parent)
    firmware = os.environ.get('OVMF')
    if not firmware or not Path(firmware).is_file():
        sys.exit('set OVMF to an AArch64 UEFI firmware image')

    os_image = os.environ.get('ACPI_OS_IMAGE')
    psc = Path(os.environ.get('PSC_KIP', 'sysmodules/psc/out/nintendo_nx_arm64_armv8a/release/psc.kip'))
    kips = (
        Path('vendor/atmosphere/stratosphere/sm/out/nintendo_nx_arm64_armv8a/release/sm.kip'),
        Path('vendor/atmosphere/stratosphere/pm/out/nintendo_nx_arm64_armv8a/release/pm.kip'),
        psc,
        Path('sysmodules/tests/acpi_shutdown_probe/out/nintendo_nx_arm64_armv8a/release/acpi_shutdown_probe.kip'),
    )
    inputs = (Path(os_image),) if os_image else (BOOTLOADER, KERNEL, *kips)
    for item in inputs:
        if not item.is_file():
            sys.exit(f'missing {item}')

    try:
        with tempfile.TemporaryDirectory(prefix='hzn-acpi-', dir='/tmp') as tmp:
            work = Path(tmp)
            image = make_boot_image(work, os_image, kips)
            run_qemu(work, firmware, image, use_nvme=bool(os_image))
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'ACPI power-down test failed: {exc}')
    print('QEMU ACPI power-down passed')


if __name__ == '__main__':
    main()
