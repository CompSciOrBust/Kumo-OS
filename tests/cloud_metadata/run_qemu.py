#!/usr/bin/env python3
"""Exercise the cloud metadata service through Horizon CMIF and a local emulator."""
import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]


class Server(ThreadingHTTPServer):
    token_calls = 0
    aws_credential_calls = 0
    errors = []
    mode = "gcp"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def reply(self, code, body=b"", flavor=False):
        self.send_response(code)
        if flavor:
            self.send_header("Metadata-Flavor", "Google")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_PUT(self):
        is_aws_probe = (
            self.server.mode in ("aws", "conflict")
            and self.path == "/latest/api/token"
            and self.headers.get("X-aws-ec2-metadata-token-ttl-seconds") == "60"
        )
        if is_aws_probe:
            self.reply(200, b"aws-test-session")
        else:
            self.reply(404)

    def do_GET(self):
        if self.path == "/latest/dynamic/instance-identity/document" and self.server.mode in (
            "aws",
            "conflict",
        ):
            if self.headers.get("X-aws-ec2-metadata-token") != "aws-test-session":
                self.server.errors.append("missing AWS session")
                self.reply(400)
                return
            document = (
                b'{"instanceId":"i-test","region":"eu-west-2",'
                b'"availabilityZone":"eu-west-2a","privateIp":"10.2.3.4","instanceType":"t4g.medium"}'
            )
            self.reply(200, document)
            return

        if (
            self.path.startswith("/latest/meta-data/iam/security-credentials/")
            and self.server.mode == "aws"
        ):
            if self.headers.get("X-aws-ec2-metadata-token") != "aws-test-session":
                self.server.errors.append("missing AWS session")
                self.reply(400)
                return
            if self.path.endswith("security-credentials/"):
                self.reply(200, b"test-role")
            elif self.path.endswith("security-credentials/test-role"):
                self.server.aws_credential_calls += 1
                body = {
                    "Code": "Success",
                    "AccessKeyId": "AKIDEXAMPLE",
                    "SecretAccessKey": "test-secret",
                    "Token": "test-session-token",
                    "Expiration": "2030-01-01T01:00:00Z",
                }
                self.reply(200, json.dumps(body).encode())
            else:
                self.reply(404)
            return

        if self.path.startswith("/latest/meta-data/tags/instance/") and self.server.mode == "aws":
            if self.headers.get("X-aws-ec2-metadata-token") != "aws-test-session":
                self.server.errors.append("missing AWS session")
                self.reply(400)
                return
            key = self.path.rsplit("/", 1)[1]
            values = {"Name": b"aws-test-vm", "UPLOADS_BUCKET": b"test-bucket"}
            if key in values:
                self.reply(200, values[key])
            else:
                self.reply(404)
            return

        if self.server.mode not in ("gcp", "conflict"):
            self.reply(404)
            return
        if self.headers.get("Metadata-Flavor") != "Google":
            self.server.errors.append("missing metadata header")
            self.reply(400)
            return

        fields = {
            "/computeMetadata/v1/": b"instance/",
            "/computeMetadata/v1/instance/zone": b"projects/123/zones/europe-west2-a",
            "/computeMetadata/v1/instance/id": b"123456789",
            "/computeMetadata/v1/instance/name": b"test-vm",
            "/computeMetadata/v1/instance/machine-type": b"projects/123/machineTypes/t2a-standard-4",
            "/computeMetadata/v1/instance/attributes/UPLOADS_BUCKET": b"test-bucket",
            "/computeMetadata/v1/instance/network-interfaces/0/ip": b"10.1.2.3",
        }
        token_path = "/computeMetadata/v1/instance/service-accounts/default/token"
        if self.path == token_path:
            self.server.token_calls += 1
            token = b'{"access_token":"test-token","token_type":"Bearer","expires_in":3600}'
            self.reply(200, token, True)
        elif self.path in fields:
            self.reply(200, fields[self.path], True)
        else:
            self.reply(404, b"", True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--firmware", default=os.environ.get("OVMF"), required=not os.environ.get("OVMF")
    )
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--provider", choices=["gcp", "aws", "other", "conflict"], default="gcp")
    args = parser.parse_args()
    subprocess.run(
        ["python3", "scripts/build-os.py", "configs/cloud-metadata-test.conf", "--no-kernel"],
        cwd=ROOT,
        check=True,
    )

    server = Server(("127.0.0.1", 18766), Handler)
    server.mode = args.provider
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    image = ROOT / "build/os/cloud-metadata-test/disk.img"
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
    try:
        with tempfile.TemporaryDirectory(prefix="cloud-test-") as tmp:
            log = Path(tmp) / "qemu.log"
            with log.open("wb") as output_file:
                process = subprocess.Popen(
                    command, stdin=subprocess.DEVNULL, stdout=output_file, stderr=subprocess.STDOUT
                )
                try:
                    deadline = time.monotonic() + args.timeout
                    while time.monotonic() < deadline:
                        output = log.read_text(errors="replace")
                        if "[cloud_test] COMPLETE" in output or process.poll() is not None:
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
            print("\n".join(line for line in output.splitlines() if "[cloud_test]" in line))
            if "[cloud_test] COMPLETE failures=0" not in output or "[cloud_test] FAIL" in output:
                raise SystemExit("cloud metadata integration test failed")
            expected = "OTHER" if args.provider == "conflict" else args.provider.upper()
            if "[cloud_test] PROVIDER " + expected not in output:
                raise SystemExit("unexpected provider")
            if server.aws_credential_calls != (1 if args.provider == "aws" else 0):
                raise SystemExit(f"unexpected AWS credential calls: {server.aws_credential_calls}")
            expected_token_calls = 1 if args.provider == "gcp" else 0
            if server.token_calls != expected_token_calls or server.errors:
                raise SystemExit(
                    f"emulator failure: token calls={server.token_calls} errors={server.errors}"
                )
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    print("cloud metadata IPC integration passed")


if __name__ == "__main__":
    main()
