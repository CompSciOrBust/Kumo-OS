#!/usr/bin/env python3
"""Test bucket's instance identity source through both Horizon services."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

from run_qemu import Handler, Server as MetadataServer

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/bucket"))
from gcs_mock import Server as GcsServer


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--firmware", default=os.environ.get("OVMF"), required=not os.environ.get("OVMF")
    )
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    subprocess.run(
        ["python3", "scripts/build-os.py", "configs/cloud-bucket-test.conf", "--no-kernel"],
        cwd=ROOT,
        check=True,
    )
    image = ROOT / "build/os/cloud-bucket-test/disk.img"

    with tempfile.TemporaryDirectory(prefix="cloud-bucket-") as tmp:
        tmp = Path(tmp)
        fixture = tmp / "bucket"
        fixture.mkdir()
        config = {
            "version": 1,
            "buckets": {"test": {"provider": "gcp", "bucket": {"setting": "UPLOADS_BUCKET"}}},
        }
        (fixture / "config.json").write_text(json.dumps(config))
        subprocess.run(
            ["python3", "scripts/hzdisk.py", "put", str(image), "SYSTEM", str(fixture), "/bucket"],
            cwd=ROOT,
            check=True,
        )

        metadata = MetadataServer(("127.0.0.1", 18766), Handler)
        gcs = GcsServer("/dev/null")
        servers = (metadata, gcs)
        threads = [threading.Thread(target=server.serve_forever, daemon=True) for server in servers]
        for thread in threads:
            thread.start()
        command = [
            "qemu-system-aarch64",
            "-device",
            "virtio-rng-pci",
            "-machine",
            "virt,gic-version=3",
            "-cpu",
            "cortex-a57",
            "-smp",
            "4",
            "-m",
            "4G",
            "-bios",
            args.firmware,
            "-drive",
            f"file={image},if=none,id=nvme0,format=raw",
            "-device",
            "nvme,drive=nvme0,serial=horizon0",
            "-netdev",
            "user,id=net0",
            "-device",
            "virtio-net-pci,netdev=net0",
            "-display",
            "none",
            "-serial",
            "stdio",
        ]
        log = tmp / "qemu.log"
        try:
            with log.open("wb") as output_file:
                process = subprocess.Popen(
                    command, stdin=subprocess.DEVNULL, stdout=output_file, stderr=subprocess.STDOUT
                )
                try:
                    deadline = time.monotonic() + args.timeout
                    while time.monotonic() < deadline:
                        output = log.read_text(errors="replace")
                        if "[bucket_test] COMPLETE" in output or process.poll() is not None:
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
            output = log.read_text(errors="replace")
            print("\n".join(line for line in output.splitlines() if "[bucket_test]" in line))
            if "[bucket_test] COMPLETE failures=0" not in output or "[bucket_test] FAIL" in output:
                raise SystemExit("bucket metadata integration failed")
            if metadata.token_calls != 1 or metadata.errors or gcs.errors:
                raise SystemExit("metadata or GCS emulator error")
        finally:
            for server in servers:
                server.shutdown()
                server.server_close()
            for thread in threads:
                thread.join()
    print("bucket metadata identity integration passed")


if __name__ == "__main__":
    main()
