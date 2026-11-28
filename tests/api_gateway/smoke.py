"""Build a scratch gateway image and exercise real HTTP(S), streams, and WS IPC in QEMU."""
import argparse
import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
PROFILE = ROOT / "sysmodules/api_gateway/gateway.conf"
FIXTURE = "/api/v1/fixture"
EXPECTED_SIZE = 1_048_593


def provision(directory, http_port, https_port):
    subprocess.run(
        [sys.executable, "scripts/build-os.py", str(PROFILE), "--no-kernel",
         "--no-modules", "--out", str(directory / "os")],
        cwd=ROOT, check=True,
    )
    image = directory / "os/disk.img"
    staging = directory / "system"
    gateway = staging / "api_gateway"
    gateway.mkdir(parents=True)
    (gateway / "config.json").write_text(json.dumps({
        "version": 1,
        "http": {"port": http_port, "bind": "primary"},
        "https": {"port": https_port, "bind": "primary",
                  "certificate": "cert.pem", "private_key": "key.pem"},
    }))
    cert = gateway / "cert.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
         "-keyout", str(gateway / "key.pem"), "-out", str(cert),
         "-days", "2", "-subj", "/CN=127.0.0.1",
         "-addext", "subjectAltName=IP:127.0.0.1"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True,
    )
    subprocess.run(
        [sys.executable, "scripts/hzdisk.py", "put", str(image),
         "SYSTEM", str(staging), "/"], cwd=ROOT, check=True,
    )
    return image, cert


def request(port, path, *, context=None, method="GET", body=None, headers=None):
    con = (http.client.HTTPSConnection("127.0.0.1", port, context=context, timeout=6)
           if context else http.client.HTTPConnection("127.0.0.1", port, timeout=6))
    try:
        con.request(method, path, body=body, headers=headers or {})
        response = con.getresponse()
        return response.status, dict(response.getheaders()), response.read()
    finally:
        con.close()


def wait_for_fixture(process, port):
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("QEMU exited before the gateway fixture registered")
        try:
            status, _, _ = request(port, FIXTURE)
            if status == 200:
                return
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(0.25)
    raise RuntimeError("The gateway fixture did not register in time")


def masked_frame(opcode, payload, final=True):
    if len(payload) >= 126:
        raise ValueError("the test encoder supports short frames")
    mask = b"mask"
    return bytes([(0x80 if final else 0) | opcode, 0x80 | len(payload)]) + mask + bytes(
        value ^ mask[i % 4] for i, value in enumerate(payload)
    )


def read_frame(reader):
    first, second = reader.read(2)
    assert first & 0x80 and not second & 0x80
    length = second & 127
    if length == 126:
        length = int.from_bytes(reader.read(2), "big")
    if length == 127:
        length = int.from_bytes(reader.read(8), "big")
    data = reader.read(length)
    assert len(data) == length
    return first & 15, data


def check_websocket(port, context):
    raw = socket.create_connection(("127.0.0.1", port), timeout=6)
    with context.wrap_socket(raw, server_hostname="127.0.0.1") if context else raw as con:
        scheme = "https" if context else "http"
        con.sendall(f"GET {FIXTURE}/ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                    f"Origin: {scheme}://127.0.0.1:{port}\r\n"
                    "Connection: Upgrade\r\nUpgrade: websocket\r\n"
                    "Sec-WebSocket-Version: 13\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n".encode())
        with con.makefile("rb") as reader:
            assert reader.readline() == b"HTTP/1.1 101 Switching Protocols\r\n"
            headers = {}
            while (line := reader.readline()) != b"\r\n":
                if not line:
                    raise RuntimeError("incomplete upgrade response")
                key, value = line.split(b":", 1)
                headers[key.lower()] = value.strip()
            assert headers[b"sec-websocket-accept"] == b"s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
            assert read_frame(reader) == (1, b"fixture ready")
            con.sendall(masked_frame(1, b"hel", final=False) +
                        masked_frame(9, b"ping") + masked_frame(0, b"lo"))
            assert read_frame(reader) == (10, b"ping")
            assert read_frame(reader) == (1, b"hello")
            con.sendall(masked_frame(2, b"\x00\xff"))
            assert read_frame(reader) == (2, b"\x00\xff")
            con.sendall(masked_frame(8, b"\x03\xe8"))
            assert read_frame(reader) == (8, b"\x03\xe8")


def check_websocket_concurrency(port):
    def open_channel():
        con = socket.create_connection(("127.0.0.1", port), timeout=6)
        con.settimeout(6)
        con.sendall(f"GET {FIXTURE}/ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                    f"Origin: http://127.0.0.1:{port}\r\n"
                    "Connection: Upgrade\r\nUpgrade: websocket\r\n"
                    "Sec-WebSocket-Version: 13\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n".encode())
        reader = con.makefile("rb")
        assert reader.readline() == b"HTTP/1.1 101 Switching Protocols\r\n"
        while (line := reader.readline()) != b"\r\n":
            if not line:
                raise RuntimeError("incomplete upgrade response")
        assert read_frame(reader) == (1, b"fixture ready")
        return con, reader

    first, first_reader = open_channel()
    try:
        second, second_reader = open_channel()
        try:
            first.sendall(masked_frame(1, b"__slow__"))
            assert read_frame(first_reader) == (1, b"slow-start")
            first.sendall(masked_frame(1, b"after"))
            second.sendall(masked_frame(1, b"other"))
            second.settimeout(1)
            assert read_frame(second_reader) == (1, b"other")
            assert read_frame(first_reader) == (1, b"__slow__")
            assert read_frame(first_reader) == (1, b"after")
        finally:
            second_reader.close()
            second.close()
    finally:
        first_reader.close()
        first.close()


def check_http(port, context):
    status, _, _ = request(port, "/", context=context)
    assert status == 404
    for path in ("/healthz", "/readyz"):
        status, _, body = request(port, path, context=context)
        assert status == 200 and json.loads(body) == {"status": "ok"}, (status, body)
    status, _, body = request(port, FIXTURE + "/echo", method="POST", body=b"ipc echo", context=context)
    assert status == 200 and body == b"ipc echo", (status, body)
    status, headers, body = request(port, FIXTURE + "/echo", method="POST", body=b"headers",
                                    headers={"X-Fixture-Header": "hello"}, context=context)
    assert status == 200 and body == b"headers" and headers["x-fixture-echo"] == "hello"
    status, headers, body = request(port, FIXTURE + "/echo", method="POST", body=b"filtered",
                                    headers={"Connection": "X-Fixture-Header",
                                             "X-Fixture-Header": "hidden"}, context=context)
    assert status == 200 and body == b"filtered" and "x-fixture-echo" not in headers
    status, headers, _ = request(port, FIXTURE + "/echo", method="POST", body=b"",
                                 headers={"X-Fixture-Mode": "auth"}, context=context)
    assert status == 401 and headers["WWW-Authenticate"] == "Bearer"
    status, _, body = request(port, FIXTURE + "/echo", method="POST", body=b"authorized",
                              headers={"X-Fixture-Mode": "auth", "Authorization": "Bearer fixture-token"},
                              context=context)
    assert status == 200 and body == b"authorized"
    status, headers, _ = request(port, FIXTURE + "/echo", context=context)
    assert status == 405 and headers["Allow"] == "POST"
    status, _, _ = request(port, FIXTURE, context=context, headers={"Origin": "http://invalid.example"})
    assert status == 403

    status, _, body = request(port, FIXTURE + "/upload", method="POST", body=b"not wanted",
                              headers={"X-Fixture-Mode": "reject"}, context=context)
    assert status == 403 and body == b"rejected", (status, body)
    upload = bytes(range(251)) * 4096
    status, _, body = request(port, FIXTURE + "/upload", method="POST", body=upload, context=context)
    assert status == 200 and body == f"{len(upload)} {sum(upload)}".encode(), (status, body)
    con = (http.client.HTTPSConnection("127.0.0.1", port, context=context, timeout=10)
           if context else http.client.HTTPConnection("127.0.0.1", port, timeout=10))
    try:
        chunks = (upload[i:i + 4096] for i in range(0, len(upload), 4096))
        con.request("POST", FIXTURE + "/upload", body=chunks, encode_chunked=True)
        response = con.getresponse()
        body = response.read()
        assert response.status == 200 and body == f"{len(upload)} {sum(upload)}".encode(), (response.status, body)
    finally:
        con.close()
    con = (http.client.HTTPSConnection("127.0.0.1", port, context=context, timeout=10)
           if context else http.client.HTTPConnection("127.0.0.1", port, timeout=10))
    try:
        con.putrequest("POST", FIXTURE + "/upload")
        con.putheader("Content-Length", str(2 * 1024 * 1024 + 1))
        con.endheaders()
        response = con.getresponse()
        assert response.status == 413
        response.read()
    finally:
        con.close()

    expected = (bytes(range(251)) * (EXPECTED_SIZE // 251 + 1))[:EXPECTED_SIZE]
    for suffix, framing in (("/stream", "Content-Length"), ("/chunked", "Transfer-Encoding")):
        status, headers, body = request(port, FIXTURE + suffix, context=context)
        assert status == 200 and body == expected, (suffix, status, len(body))
        assert headers[framing] == (str(EXPECTED_SIZE) if framing == "Content-Length" else "chunked")
        if framing == "Transfer-Encoding":
            assert headers["X-Fixture-Stream"] == "yes"
        if framing == "Content-Length":
            assert headers["Content-Disposition"] == 'attachment; filename="fixture.bin"'


def check_connection_capacity(port):
    # Keep more than the former 32-slot limit open at once. A partial request
    # keeps each accepted connection occupied without consuming controller work.
    connections = []
    try:
        for _ in range(96):
            conn = socket.create_connection(("127.0.0.1", port), timeout=5)
            conn.settimeout(6)
            conn.sendall(f"GET /healthz HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nX-Hold: ".encode())
            connections.append(conn)
        # Give the gateway time to accept the sockets while all remain held.
        time.sleep(0.5)
        def finish(conn):
            try:
                conn.sendall(b"test\r\n\r\n")
                with conn.makefile("rb") as response:
                    return response.readline().startswith(b"HTTP/1.1 200 ")
            except OSError:
                return False
        with concurrent.futures.ThreadPoolExecutor(max_workers=96) as workers:
            passed = sum(workers.map(finish, connections))
        assert passed > 64, f"only {passed} held connections completed"
        print(f"Connection capacity: {passed}/96 held connections completed.", flush=True)
    finally:
        for conn in connections:
            conn.close()
    # Excess connections or descriptor exhaustion must not kill the gateway.
    assert request(port, "/healthz")[0] == 200


def check_slow_reader(port):
    # Keep a download paused while asking the same controller for another reply.
    with socket.socket() as con:
        con.settimeout(6)
        con.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        con.connect(("127.0.0.1", port))
        con.sendall(f"GET {FIXTURE}/stream HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n\r\n".encode())
        with con.makefile("rb") as response:
            assert response.readline() == b"HTTP/1.1 200 OK\r\n"
            while (line := response.readline()) != b"\r\n":
                if not line:
                    raise RuntimeError("incomplete stream headers")
            time.sleep(0.25)
            status, _, body = request(port, FIXTURE + "/echo", method="POST", body=b"concurrent")
            assert status == 200 and body == b"concurrent", (status, body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--http-port", type=int, default=18080)
    parser.add_argument("--https-port", type=int, default=18443)
    parser.add_argument("--log", type=Path, required=True)
    args = parser.parse_args()
    if not ssl.HAS_TLSv1_3:
        parser.error("a Python runtime with TLS 1.3 is required")
    firmware = os.environ.get("OVMF")
    if not firmware:
        parser.error("set OVMF to the path of the QEMU AArch64 firmware")

    with tempfile.TemporaryDirectory(prefix="horizon-api-gateway-") as temp:
        image, certificate = provision(Path(temp), args.http_port, args.https_port)
        context = ssl.create_default_context(cafile=str(certificate))
        context.minimum_version = ssl.TLSVersion.TLSv1_3
        forward = (f"user,id=net0,hostfwd=tcp:127.0.0.1:{args.http_port}-:{args.http_port},"
                   f"hostfwd=tcp:127.0.0.1:{args.https_port}-:{args.https_port}")
        command = [
            "qemu-system-aarch64", "-device", "virtio-rng-pci", "-machine", "virt,gic-version=3",
            "-cpu", "cortex-a57", "-smp", "4", "-m", "2G", "-bios", firmware,
            "-drive", f"file={image},if=none,id=nvme0,format=raw",
            "-device", "nvme,drive=nvme0,serial=horizon0", "-netdev", forward,
            "-device", "virtio-net-pci,netdev=net0", "-display", "none", "-serial", "stdio",
        ]
        with args.log.open("wb") as log, subprocess.Popen(
            command, stdin=subprocess.DEVNULL, stdout=log, stderr=log
        ) as guest:
            try:
                wait_for_fixture(guest, args.http_port)
                with concurrent.futures.ThreadPoolExecutor(max_workers=2) as workers:
                    checks = [workers.submit(check_http, args.http_port, None),
                              workers.submit(check_http, args.https_port, context)]
                    for check in checks:
                        check.result()
                check_connection_capacity(args.http_port)
                check_slow_reader(args.http_port)
                check_websocket(args.http_port, None)
                check_websocket(args.https_port, context)
                check_websocket_concurrency(args.http_port)
            finally:
                guest.terminate()
    print("QEMU gateway HTTP, HTTPS, connection capacity, fixed and chunked downloads, ws, and wss passed.")


if __name__ == "__main__":
    main()
