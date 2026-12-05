#!/usr/bin/env python3
"""Run the SQLite integration program twice on a dedicated test disk."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', default='build/os/sqlite-test/disk.img')
    parser.add_argument('--block-size', type=int, choices=(512, 4096), default=512,
                        help='NVMe block size matching the test image')
    parser.add_argument('--firmware', default=os.environ.get('OVMF'), required=not os.environ.get('OVMF'))
    parser.add_argument('--timeout', type=float, default=120)
    args = parser.parse_args()
    if not Path(args.image).is_file():
        parser.error('build the dedicated image first: make os CONFIG=configs/sqlite-test.conf')
    command = ['qemu-system-aarch64', '-device', 'virtio-rng-pci',
               '-machine', 'virt,gic-version=3', '-cpu', 'cortex-a57',
               '-smp', '4', '-m', '4G', '-bios', args.firmware, '-drive',
               f'file={args.image},if=none,id=nvme0,format=raw', '-device',
               f'nvme,drive=nvme0,serial=horizon0,logical_block_size={args.block_size},physical_block_size={args.block_size}',
               '-netdev', 'user,id=net0',
               '-device', 'virtio-net-pci,netdev=net0', '-display', 'none', '-serial', 'stdio']
    for expected_boot in ('first', 'repeat'):
        with tempfile.NamedTemporaryFile() as log:
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + args.timeout
                output = ''
                while time.monotonic() < deadline:
                    output = Path(log.name).read_bytes().decode('utf-8', errors='replace')
                    if '[sqlite_test] COMPLETE' in output or process.poll() is not None:
                        break
                    time.sleep(0.5)
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                output = Path(log.name).read_bytes().decode('utf-8', errors='replace')
        lines = [line for line in output.splitlines() if '[sqlite_test]' in line]
        print('\n'.join(lines), flush=True)
        expected = f'[sqlite_test] COMPLETE failures=0 boot={expected_boot}'
        if expected not in output or '[sqlite_test] FAIL ' in output:
            print(output, flush=True)
            raise SystemExit(f'SQLite integration test failed or timed out on {expected_boot} boot')
    print('SQLite integration test passed across two boots')


if __name__ == '__main__':
    main()
