#!/usr/bin/env python3
"""Build and boot a fake-provider bucket IPC integration image."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import threading
from gcs_mock import Server

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--firmware", default=os.environ.get("OVMF"), required=not os.environ.get("OVMF")
    )
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    subprocess.run(
        ["python3", "scripts/build-os.py", "configs/bucket-test.conf", "--no-kernel"],
        cwd=ROOT,
        check=True,
    )
    image = ROOT / "build/os/bucket-test/disk.img"
    with tempfile.TemporaryDirectory(prefix="horizon-bucket-test-") as tmp:
        tmp = Path(tmp)
        system = tmp / "system"
        fixture = system / "bucket"
        fixture.mkdir(parents=True)
        credentials = system / "credentials"
        credentials.mkdir()
        subprocess.run(
            [
                "openssl",
                "genpkey",
                "-algorithm",
                "RSA",
                "-pkeyopt",
                "rsa_keygen_bits:2048",
                "-out",
                str(tmp / "key.pem"),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        subprocess.run(
            [
                "openssl",
                "pkey",
                "-in",
                str(tmp / "key.pem"),
                "-pubout",
                "-out",
                str(tmp / "pub.pem"),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        mock = Server(str(tmp / "pub.pem"))
        thread = threading.Thread(target=mock.serve_forever, daemon=True)
        thread.start()
        config = {
            "version": 1,
            "buckets": {
                "test": {
                    "provider": "gcp",
                    "bucket": "test-bucket",
                    "credential": {
                        "type": "gcp_service_account_file",
                        "path": "system:/credentials/key.json",
                    },
                },
            },
        }
        (fixture / "config.json").write_text(json.dumps(config))
        (credentials / "key.json").write_text(
            json.dumps(
                {
                    "type": "service_account",
                    "client_email": "test@example.invalid",
                    "private_key_id": "test",
                    "private_key": (tmp / "key.pem").read_text(),
                }
            )
        )
        subprocess.run(
            ["python3", "scripts/hzdisk.py", "put", str(image), "SYSTEM", str(system), "/"],
            cwd=ROOT,
            check=True,
        )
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
        log_path = tmp / "qemu.log"
        with log_path.open("wb") as log:
            process = subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT
            )
            try:
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    text = log_path.read_text(errors="replace")
                    if "[bucket_test] COMPLETE" in text or process.poll() is not None:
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
        mock.shutdown()
        mock.server_close()
        thread.join()
        text = log_path.read_text(errors="replace")
        if mock.errors:
            raise SystemExit("Mock GCS errors: " + repr(mock.errors))
        print("\n".join((line for line in text.splitlines() if "[bucket_test]" in line)))
        if ("[bucket_test] COMPLETE failures=0" not in text or "[bucket_test] presign passed" not in text
                or "[bucket_test] FAIL" in text):
            raise SystemExit("Bucket IPC integration test failed or timed out")
        saved = tmp / "saved.json"
        subprocess.run(
            ["python3", "scripts/hzdisk.py", "get", str(image), "SYSTEM", "/bucket/config.json", str(saved)],
            cwd=ROOT,
            check=True,
        )
        expected = {**config, "credentials": {}}
        if json.loads(saved.read_text()) != expected:
            raise SystemExit("Bucket configuration after persistent and runtime-only removals is incorrect")
    print("Bucket IPC integration test passed with the local GCS protocol emulator")


if __name__ == "__main__":
    main()
