#!/usr/bin/env python3
"""Exercise provisioning IPC and its persistent journal without cloud credentials."""

import argparse
import json
import os
import re
from pathlib import Path
import selectors
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def run(*command):
    subprocess.run(command, cwd=ROOT, check=True)


def boot(image, firmware, phase):
    command = [
        "qemu-system-aarch64", "-machine", "virt,gic-version=3", "-cpu", "cortex-a57",
        "-smp", "4", "-m", "2G", "-device", "virtio-rng-pci", "-bios", str(firmware),
        "-drive", f"file={image},if=none,id=nvme0,format=raw",
        "-device", "nvme,drive=nvme0,serial=horizon0", "-netdev", "user,id=net0,restrict=on",
        "-device", "virtio-net-pci,netdev=net0", "-display", "none", "-serial", "stdio",
    ]
    expected = f"[provision_test] {phase} failures=0".encode()
    output = bytearray()
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as guest:
        with selectors.DefaultSelector() as selector:
            selector.register(guest.stdout, selectors.EVENT_READ)
            deadline = time.monotonic() + 60
            try:
                while time.monotonic() < deadline and selector.select(max(0, deadline - time.monotonic())):
                    chunk = os.read(guest.stdout.fileno(), 8192)
                    if not chunk:
                        break
                    output.extend(chunk)
                    if re.search(rb"\[provision_test\] (?:CREATE|RECOVER) failures=\d+\r?\n", output):
                        break
            finally:
                if guest.poll() is None:
                    guest.terminate()
                    guest.wait(timeout=10)
    if expected not in output:
        sys.stderr.buffer.write(output)
        raise SystemExit(f"Provisioning {phase.lower()} test failed")
    print(expected.decode(), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path, default=os.environ.get("OVMF"), required="OVMF" not in os.environ)
    args = parser.parse_args()
    run("make", "-C", "sysmodules/vm")
    run("make", "-C", "sysmodules/tests/provision_test_svc")
    run("make", "-C", "sysmodules/tests/provision_test")
    with tempfile.TemporaryDirectory(prefix="hz-provision-test-") as directory:
        root = Path(directory)
        boot_dir = root / "boot"
        image = boot_dir / "disk.img"
        run(sys.executable, "scripts/build-os.py", "configs/provision-test.conf",
            "--no-kernel", "--no-modules", "--out", str(boot_dir))
        stage = root / "stage"
        (stage / "credentials").mkdir(parents=True)
        (stage / "provision").mkdir()
        (stage / "credentials/aws").write_text(
            "[default]\naws_access_key_id=FAKE1234\naws_secret_access_key=test-only\n"
        )
        key = subprocess.check_output(
            ["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048"],
            text=True, stderr=subprocess.DEVNULL,
        )
        (stage / "credentials/google.json").write_text(json.dumps({
            "type": "service_account", "private_key_id": "test",
            "client_email": "test@example.invalid", "private_key": key,
        }))
        (stage / "vm").mkdir()
        (stage / "vm/config.json").write_text('{"version":1,"instances":{}}')
        (stage / "provision/config.json").write_text(json.dumps({
            "version": 1,
            "providers": {
                "aws": {"credential": {"type": "aws_credentials_file", "path": "system:/credentials/aws"}},
                "gcp": {"credential": {
                    "type": "gcp_service_account_file", "path": "system:/credentials/google.json",
                }},
            },
            "vm_templates": {
                "worker-aws": {
                    "provider": "aws", "account": "123456789012", "region": "eu-west-2",
                    "launch_template_id": "lt-12345678901234567", "launch_template_version": "7",
                },
                "worker-gcp": {
                    "provider": "gcp", "project": "example-project", "zone": "europe-west2-a",
                    "instance_template": "projects/example-project/global/instanceTemplates/worker-v7",
                },
            },
        }))
        run(sys.executable, "scripts/hzdisk.py", "put", str(image), "SYSTEM", str(stage), "/")
        boot(image, args.firmware, "CREATE")
        recovery = root / "recovery"
        recovery.mkdir()
        (recovery / "vm-recovery-enabled").touch()
        run(sys.executable, "scripts/hzdisk.py", "put", str(image), "SYSTEM", str(recovery), "/")
        boot(image, args.firmware, "RECOVER")


if __name__ == "__main__":
    main()
