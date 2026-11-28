"""Boot the real asset controller and gateway in QEMU and load assets over HTTP."""
import argparse
import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]

def request(port, path, method="GET"):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=6)
    try:
        connection.request(method, path)
        response = connection.getresponse()
        return response.status, dict(response.getheaders()), response.read()
    finally:
        connection.close()


def provision(directory, http_port):
    profile = Path(__file__).with_name("integration.conf")
    subprocess.run([sys.executable, "scripts/build-os.py", str(profile), "--no-kernel",
                    "--no-modules", "--out", str(directory / "os")], cwd=ROOT, check=True)
    image = directory / "os/disk.img"
    gateway = directory / "gateway/api_gateway"
    gateway.mkdir(parents=True)
    (gateway / "config.json").write_text(json.dumps({
        "version": 1, "http": {"port": http_port, "bind": "primary"},
    }))
    subprocess.run([sys.executable, "scripts/hzdisk.py", "put", str(image), "SYSTEM",
                    str(gateway.parent), "/"], cwd=ROOT, check=True)
    return image

INDEX = b'<!doctype html><title>Asset integration</title>'
NOT_FOUND = b'<!doctype html><title>Missing</title>'
BINARY = bytes(i % 251 for i in range(160_019))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--http-port', type=int, default=29417)
    parser.add_argument('--log', type=Path, required=True)
    args = parser.parse_args()
    firmware = os.environ.get('OVMF')
    if not firmware:
        parser.error('set OVMF to the QEMU AArch64 firmware')
    with tempfile.TemporaryDirectory(prefix='assets-integration-') as temp:
        directory = Path(temp)
        image = provision(directory, args.http_port)
        staging = directory / 'assets'
        config = staging / 'asset_controller'
        files = directory / 'user' / 'web'
        (files / 'pages').mkdir(parents=True)
        (files / 'images').mkdir()
        (files / 'api').mkdir()
        config.mkdir(parents=True)
        (config / 'config.json').write_text(json.dumps({
            'base_path': 'user:/web', 'index_file': 'pages/home.html',
            'not_found_file': 'pages/404.html',
        }))
        (files / 'pages/home.html').write_bytes(INDEX)
        (files / 'pages/404.html').write_bytes(NOT_FOUND)
        (files / 'images/data.png').write_bytes(BINARY)
        (files / 'api/missing').write_bytes(b'fallback asset')
        subprocess.run([sys.executable, 'scripts/hzdisk.py', 'put', str(image),
                        'SYSTEM', str(staging), '/'], cwd=ROOT, check=True)
        subprocess.run([sys.executable, 'scripts/hzdisk.py', 'put', str(image),
                        'USER', str(directory / 'user'), '/'], cwd=ROOT, check=True)
        forward = f'user,id=net0,hostfwd=tcp:127.0.0.1:{args.http_port}-:{args.http_port}'
        command = ['qemu-system-aarch64', '-device', 'virtio-rng-pci', '-machine', 'virt,gic-version=3',
                   '-cpu', 'cortex-a57', '-smp', '4', '-m', '2G', '-bios', firmware,
                   '-drive', f'file={image},if=none,id=nvme0,format=raw',
                   '-device', 'nvme,drive=nvme0,serial=horizon0', '-netdev', forward,
                   '-device', 'virtio-net-pci,netdev=net0', '-display', 'none', '-serial', 'stdio']
        with args.log.open('wb') as log, subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                                          stdout=log, stderr=log) as guest:
            try:
                deadline = time.monotonic() + 60
                while True:
                    if guest.poll() is not None:
                        raise RuntimeError('QEMU exited before the asset controller registered')
                    try:
                        status, _, body = request(args.http_port, '/')
                        if status == 200 and body == INDEX:
                            break
                    except (OSError, http.client.HTTPException):
                        pass
                    if time.monotonic() >= deadline:
                        raise RuntimeError('Timed out waiting for the asset controller; inspect the guest log')
                    time.sleep(0.25)
                status, headers, body = request(args.http_port, '/')
                assert status == 200 and body == INDEX
                assert headers.get('Content-Type') == 'text/html; charset=utf-8', headers
                status, headers, body = request(args.http_port, '/images/data.png')
                assert status == 200 and body == BINARY
                assert headers.get('Content-Type') == 'image/png', headers
                assert request(args.http_port, '/api/missing')[2] == b'fallback asset'
                status, headers, body = request(args.http_port, '/missing.txt')
                assert status == 404 and body == NOT_FOUND
                assert headers.get('Content-Type') == 'text/html; charset=utf-8', headers
                assert request(args.http_port, '/api/v1/fixture')[0] == 200
                assert request(args.http_port, '/api/v1/fixture', method='POST')[0] == 405
                assert request(args.http_port, '/healthz')[0] == 200
            finally:
                guest.terminate()
                guest.wait(timeout=10)
    print('Asset controller QEMU integration passed.')


if __name__ == '__main__':
    main()
