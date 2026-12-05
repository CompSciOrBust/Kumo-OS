#!/usr/bin/env python3
"""Kill QEMU at SQLite commit checkpoints and verify recovery through IPC."""
import argparse
from contextlib import closing
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[2]
BASE = ROOT / 'build/os/sqlite-test'
VARIANT = Path('out/nintendo_nx_arm64_armv8a/crash-test')
CHECKPOINTS = (
    'after journal sync, before database writes',
    'after three database page writes, before database sync',
    'after database sync, before journal deletion',
    'after journal deletion and volume commit',
)


def run(*command):
    subprocess.run(command, cwd=ROOT, check=True, stdout=subprocess.DEVNULL)


def disk_tool(tool, *arguments):
    run(sys.executable, ROOT / f'scripts/{tool}.py', *arguments)


def put(image, source, destination):
    disk_tool('hzdisk', 'put', image, 'SDCARD', source, destination)


def prepare_image(work, block_size):
    image = work / 'disk.img'
    esp = work / 'esp'
    efi = esp / 'EFI/BOOT'
    efi.mkdir(parents=True)
    shutil.copy(ROOT / 'build/BOOTAA64.EFI', efi)
    shutil.copy(ROOT / 'build/kernel.bin', esp)
    shutil.copytree(BASE / 'kips', esp / 'kips')
    ncas = work / 'ncas'
    for module, directory, program_id in (
        ('sqlite', 'sqlite', '0x01000000000010F8'),
        ('sqlite_test', 'tests/sqlite_test', '0x01000000000010F9'),
    ):
        output = ROOT / 'sysmodules' / directory / VARIANT
        code = work / module
        code.mkdir()
        shutil.copy(output / f'{module}.nso', code / 'main')
        shutil.copy(output / f'{module}.npdm', code / 'main.npdm')
        disk_tool('hznca', 'program', '--id', program_id, '--code', code, '--out', ncas)
    esp_size = '320M' if block_size == 4096 else '64M'
    layout = (f'ESP:{esp_size}:esp,PRODINFO:4M:raw,PRODINFOF:4M:fat,SAFE:64M:fat,'
              'SYSTEM:256M:fat,USER:256M:fat,SDCARD:rest:fat')
    disk_tool('hzdisk', 'create', image, '--size', '1G', '--sector-size', str(block_size),
              '--layout', layout)
    disk_tool('hzdisk', 'put', image, 'ESP', esp, '/')
    disk_tool('hznca', 'install', image, ncas)
    disk_tool('hzdisk', 'put', image, 'SYSTEM', BASE / 'system', '/')
    return image


def boot(command, log, expected, timeout, cut):
    with log.open('wb') as stream:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=stream,
                                   stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                output = log.read_bytes()
                if expected in output or b'[sqlite_test] FAIL ' in output or process.poll() is not None:
                    break
                time.sleep(0.1)
        finally:
            if process.poll() is None:
                if cut:
                    process.kill()
                else:
                    process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
    output = log.read_bytes()
    failed = b'[sqlite_test] FAIL ' in output
    if cut and expected in output and process.returncode != -signal.SIGKILL:
        raise RuntimeError(f'QEMU did not exit via SIGKILL. See {log}')
    return expected in output and not failed, b'[sqlite] serving sqlite' in output or failed


def boot_checked(command, log, expected, timeout, *, cut=False):
    success, reached_service = boot(command, log, expected, timeout, cut)
    if success:
        return
    if not reached_service:
        # Occasionally firmware or system-module startup stalls before the test runs.
        print(f'Boot stalled before SQLite started. Retrying once. See {log}', flush=True)
        log = log.with_suffix('.retry.log')
        success, _ = boot(command, log, expected, timeout, cut)
    if not success:
        raise RuntimeError(f'Did not observe {expected.decode()}. See {log}')


def inspect_cut(work, image, checkpoint):
    snapshot = work / f'{checkpoint}-database-before-recovery.db'
    disk_tool('hzdisk', 'get', image, 'SDCARD', '/crash.db', snapshot)
    data = snapshot.read_bytes()
    old = data.count(b'old:' + b'0' * 3000)
    new = data.count(b'new:' + b'0' * 3000)
    expected = {1: old == 12 and new == 0, 2: 0 < new < 12 and old + new == 12,
                3: old == 0 and new == 12, 4: old == 0 and new == 12}
    if not expected[checkpoint]:
        raise RuntimeError(f'Unexpected on-disk rows at checkpoint {checkpoint}: old={old}, new={new}')
    if checkpoint < 4:
        journal = work / f'{checkpoint}-journal-before-recovery.bin'
        disk_tool('hzdisk', 'get', image, 'SDCARD', '/crash.db-journal', journal)
        with journal.open('rb') as file:
            header = file.read(28)
        if header[:8] != bytes.fromhex('d9d505f920a163d7') or int.from_bytes(header[20:24], 'big') != 4096:
            raise RuntimeError(f'Unexpected rollback journal header at checkpoint {checkpoint}: {header.hex()}')
    print(f'  Before recovery on disk: {old} old rows, {new} new rows', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--firmware', default=os.environ.get('OVMF'), required=not os.environ.get('OVMF'))
    parser.add_argument('--block-size', type=int, choices=(512, 4096), required=True)
    parser.add_argument('--work-dir', type=Path, required=True, help='New directory for the disposable image and logs')
    parser.add_argument('--timeout', type=float, default=60)
    args = parser.parse_args()
    work = args.work_dir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    image = prepare_image(work, args.block_size)
    fixture = work / 'fixture.db'
    with closing(sqlite3.connect(fixture)) as db:
        with db:
            db.execute('PRAGMA page_size=4096')
            db.execute('CREATE TABLE fixture(id INTEGER PRIMARY KEY, payload TEXT NOT NULL)')
            db.executemany("INSERT INTO fixture VALUES (?, 'old:' || hex(zeroblob(1500)))",
                           [(i,) for i in range(1, 13)])
    phase = work / 'phase'
    geometry = f'logical_block_size={args.block_size},physical_block_size={args.block_size}'
    command = ['qemu-system-aarch64', '-device', 'virtio-rng-pci',
               '-machine', 'virt,gic-version=3', '-cpu', 'cortex-a57', '-smp', '4', '-m', '4G',
               '-bios', str(Path(args.firmware).resolve()), '-drive',
               f'file={image},if=none,id=nvme0,format=raw,cache=writethrough',
               '-device', f'nvme,drive=nvme0,serial=horizon0,{geometry}',
               '-display', 'none', '-serial', 'stdio', '-nic', 'none']
    for checkpoint, description in enumerate(CHECKPOINTS, 1):
        print(f'{args.block_size} bytes, checkpoint {checkpoint}: {description}', flush=True)
        put(image, fixture, '/crash.db')
        phase.write_text(str(checkpoint))
        put(image, phase, '/crash-phase')
        boot_checked(command, work / f'{checkpoint}-cut.log',
                     f'[sqlite_crash] CUT {checkpoint}'.encode(), args.timeout, cut=True)
        inspect_cut(work, image, checkpoint)
        recovery = 'abcd'[checkpoint - 1]
        phase.write_text(recovery)
        put(image, phase, '/crash-phase')
        boot_checked(command, work / f'{checkpoint}-recovery.log',
                     f'[sqlite_crash] RECOVERED {recovery} failures=0'.encode(),
                     args.timeout)
        print('  Recovery, integrity check, and journal cleanup passed', flush=True)


if __name__ == '__main__':
    main()
