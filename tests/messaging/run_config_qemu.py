#!/usr/bin/env python3
"""Verify messaging configuration IPC and persistence in QEMU without cloud credentials."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
PASS = "[messaging_test] COMPLETE failures=0"


def boot(image, firmware, log_path):
    with log_path.open("wb") as log:
        process = subprocess.Popen(
            ["qemu-system-aarch64", "-device", "virtio-rng-pci", "-machine", "virt,gic-version=3",
             "-cpu", "cortex-a57", "-smp", "4", "-m", "4G", "-bios", firmware,
             "-drive", f"file={image},if=none,id=nvme0,format=raw",
             "-device", "nvme,drive=nvme0,serial=horizon0",
             "-netdev", "user,id=net0", "-device", "virtio-net-pci,netdev=net0",
             "-display", "none", "-serial", "stdio"],
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        try:
            deadline = time.monotonic() + 90
            while time.monotonic() < deadline and process.poll() is None:
                if "[messaging_test] COMPLETE" in log_path.read_text(errors="replace"):
                    break
                time.sleep(0.25)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
    text = log_path.read_text(errors="replace")
    if PASS not in text:
        raise SystemExit(text)
    print("\n".join(line for line in text.splitlines() if "[messaging_test]" in line))
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", default=os.environ.get("OVMF"), required=not os.environ.get("OVMF"))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="horizon-msg-config-") as directory:
        tmp = Path(directory)
        config = tmp / "messaging-config.conf"
        base = (ROOT / "configs/messaging-push.conf").read_text()
        config.write_text(base + "\nmodule tests/messaging_test boot\n")
        output = tmp / "build"
        subprocess.run(["python3", "scripts/build-os.py", str(config), "--no-kernel", "--out", str(output)],
                       cwd=ROOT, check=True)
        image = output / "disk.img"
        system = tmp / "system"
        gateway = system / "api_gateway"
        messaging = system / "messaging"
        gateway.mkdir(parents=True)
        messaging.mkdir()
        (gateway / "config.json").write_text(json.dumps({"version": 1, "http": {"port": 29317, "bind": "primary"}}))
        initial = {
            "version": 1,
            "push_enabled": True,
            "publishers": {"cfg-test-only": {"provider": "gcp", "topic": "projects/example/topics/config-test"}},
        }
        (messaging / "config.json").write_text(json.dumps(initial))
        subprocess.run(["python3", "scripts/hzdisk.py", "put", str(image), "SYSTEM", str(system), "/"],
                       cwd=ROOT, check=True)

        first = boot(image, args.firmware, tmp / "first.log")
        if "open push subscription after gateway registration" not in first:
            raise SystemExit("Push route update was not exercised")
        saved = tmp / "saved.json"
        subprocess.run(
            ["python3", "scripts/hzdisk.py", "get", str(image), "SYSTEM", "/messaging/config.json", str(saved)],
            cwd=ROOT, check=True,
        )
        expected = {**initial, "credentials": {}, "subscriptions": {}}
        expected["publishers"]["cfg-saved"] = {"provider": "gcp", "topic": "projects/example/topics/cfg-saved"}
        if json.loads(saved.read_text()) != expected:
            raise SystemExit("Unexpected messaging configuration on disk")
        second = boot(image, args.firmware, tmp / "second.log")
        if "open persisted publisher after reboot" not in second:
            raise SystemExit("Saved publisher was not restored on reboot")


if __name__ == "__main__":
    main()
