"""Exercise the HTTP controller against a running Kumo development image."""

import argparse
import json
from pathlib import Path
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4


def request(base, path, *, method="GET", key=None, body=None, content_type=None):
    headers = {}
    if key is not None:
        headers["Idempotency-Key"] = key
    if content_type is not None:
        headers["Content-Type"] = content_type
    message = Request(base + path, data=body, headers=headers, method=method)
    try:
        with urlopen(message, timeout=10) as response:
            return response.status, response.headers, json.load(response)
    except HTTPError as error:
        return error.code, error.headers, error.read()


def upload(base, program, meta, key):
    boundary = uuid4().hex
    parts = []
    for name, path in (("program", program), ("meta", meta)):
        parts.append(
            f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="{name}"; filename="{name}.nca"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n".encode()
            + path.read_bytes() + b"\r\n"
        )
    parts.append(f"--{boundary}--\r\n".encode())
    return request(base, "/api/v1/controller/installs", method="POST", key=key,
                   body=b"".join(parts), content_type=f"multipart/form-data; boundary={boundary}")


def complete(base, accepted):
    status, headers, body = accepted
    assert status == 202, (status, body)
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        status, _, outcome = request(base, headers["Location"])
        assert status == 200, outcome
        if outcome["state"] not in {"queued", "running"}:
            assert outcome["state"] == "succeeded", outcome
            return outcome
        time.sleep(0.1)
    raise TimeoutError(headers["Location"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base_url")
    parser.add_argument("program_id", help="hex ID of a disposable, long-running fixture")
    parser.add_argument("program_v1", type=Path)
    parser.add_argument("meta_v1", type=Path)
    parser.add_argument("program_v2", type=Path)
    parser.add_argument("meta_v2", type=Path)
    args = parser.parse_args()
    base = args.base_url.rstrip("/")
    program_path = f"/api/v1/controller/programs/{args.program_id}"

    def mutate(suffix="", method="POST"):
        return complete(base, request(base, program_path + suffix, method=method, key=uuid4().hex))

    mutate(method="DELETE")
    try:
        fresh = complete(base, upload(base, args.program_v1, args.meta_v1, uuid4().hex))
        assert int(fresh["pid"]) == 0, fresh
        started = mutate("/start")
        old_pid = int(started["pid"])
        assert old_pid, started

        bad = upload(base, args.program_v2, args.meta_v1, uuid4().hex)
        assert bad[0] == 422, bad
        assert int(mutate("/start")["pid"]) == old_pid

        key = uuid4().hex
        updated = complete(base, upload(base, args.program_v2, args.meta_v2, key))
        new_pid = int(updated["pid"])
        assert new_pid and new_pid != old_pid and updated["version"] != fresh["version"], updated
        assert complete(base, upload(base, args.program_v2, args.meta_v2, key)) == updated
        assert upload(base, args.program_v1, args.meta_v1, key)[0] == 409

        mutate("/stop")
        reinstalled = complete(base, upload(base, args.program_v2, args.meta_v2, uuid4().hex))
        assert int(reinstalled["pid"]) not in {0, new_pid}, reinstalled
    finally:
        mutate(method="DELETE")
    mutate(method="DELETE")


if __name__ == "__main__":
    main()
