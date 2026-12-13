#!/usr/bin/env python3
"""Exercise the Horizon VM sysmodule against one existing EC2 or GCE VM."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
PREFIX = "[vm_live_test] "
NAME = re.compile(r"[a-z0-9](?:[a-z0-9-]*[a-z0-9])?")


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "build/os/vm-live-test/disk.img")
    parser.add_argument("--firmware", type=Path, default=os.environ.get("OVMF"))
    parser.add_argument("--timeout", type=int, default=600, help="QEMU timeout in seconds")
    parser.add_argument("--log", type=Path, help="Save QEMU serial diagnostics to a new file")
    parser.add_argument(
        "--lifecycle", action="store_true",
        help="Start and then stop the target. Supply a disposable VM that is currently stopped.",
    )

    parser.add_argument("--usage", action="store_true", help="Also test CPU and network history")
    parser.add_argument("--require-usage-data", action="store_true",
                        help="Require at least one populated CPU bucket and one bucket with both network totals")
    parser.add_argument("--restart", action="store_true", help="Also test EC2 reboot or GCE hard reset")

    providers = parser.add_subparsers(dest="provider", required=True)
    aws = providers.add_parser("aws")
    aws.add_argument("--region", required=True)
    aws.add_argument("--instance-id", required=True)
    aws.add_argument("--credentials", type=Path, required=True, help="AWS shared credentials file")
    aws.add_argument("--profile", default="default")

    gcp = providers.add_parser("gcp")
    gcp.add_argument("--project", required=True)
    gcp.add_argument("--zone", required=True)
    gcp.add_argument("--instance", required=True)
    gcp.add_argument("--credentials", type=Path, required=True, help="GCP service-account JSON key")

    args = parser.parse_args()
    args.usage = args.usage or args.require_usage_data
    if args.restart and not args.lifecycle:
        parser.error("--restart requires --lifecycle")
    if not args.firmware or not args.firmware.is_file():
        parser.error("set --firmware or OVMF to an AArch64 UEFI firmware file")
    if not args.image.is_file() or not args.credentials.is_file():
        parser.error("--image and --credentials must refer to existing files")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.log and args.log.exists():
        parser.error("--log must name a new file")
    if args.provider == "aws":
        if not NAME.fullmatch(args.region) or len(args.region) > 32:
            parser.error("invalid AWS region")
        if not re.fullmatch(r"i-(?:[0-9a-f]{8}|[0-9a-f]{17})", args.instance_id):
            parser.error("invalid EC2 instance ID")
    elif any(not NAME.fullmatch(value) or len(value) > 63 for value in (args.project, args.zone, args.instance)):
        parser.error("invalid GCP project, zone, or instance name")
    return args


def stage_image(args, work):
    image = work / "disk.img"
    shutil.copyfile(args.image, image)
    system = work / "system"
    config = system / "vm" / "config.json"
    config.parent.mkdir(parents=True)
    credentials = system / "credentials"
    credentials.mkdir()
    # Only the private temporary copy of the image receives credentials.
    shutil.copyfile(args.credentials, credentials / "vm-live")
    credential = {"path": "system:/credentials/vm-live"}
    if args.provider == "aws":
        credential.update(type="aws_credentials_file", profile=args.profile)
        target = {"provider": "aws", "region": args.region, "instance_id": args.instance_id}
    else:
        credential.update(type="gcp_service_account_file")
        target = {"provider": "gcp", "project": args.project, "zone": args.zone, "instance": args.instance}
    actions = ["info", "serial"]
    if args.lifecycle:
        actions += ["start", "stop", "state"]
    if args.usage:
        actions += ["cpu_usage", "network_usage"]
    if args.restart:
        actions.append("reboot" if args.provider == "aws" else "reset")
    target.update(credential=credential, actions=actions)
    config.write_text(json.dumps({"version": 1, "instances": {"live-test": target}}))
    subprocess.run(
        ["python3", str(ROOT / "scripts/hzdisk.py"), "put", str(image), "SYSTEM", str(system), "/"],
        check=True,
    )
    return image


def boot(args, image, log):
    env = dict(os.environ, OVMF=str(args.firmware.resolve()), NET="0")
    env.pop("TIMEOUT", None)
    with log.open("xb") as serial:
        process = subprocess.Popen(
            [str(ROOT / "scripts/run-os.sh"), str(image)],
            env=env, stdin=subprocess.DEVNULL, stdout=serial, stderr=subprocess.STDOUT,
        )
        try:
            deadline = time.monotonic() + args.timeout
            while process.poll() is None and time.monotonic() < deadline:
                output = log.read_text(errors="replace")
                if PREFIX + "PASS" in output or PREFIX + "FAIL" in output:
                    break
                time.sleep(0.25)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
    return log.read_text(errors="replace")


def check_report(args, output):
    steps = [line for line in output.splitlines() if line.startswith(PREFIX)]
    if steps:
        print("\n".join(steps))
    passed = PREFIX + "PASS" in steps
    passed &= any(line.startswith(PREFIX + "info matches rc=0x0 ") for line in steps)
    if args.usage:
        for metric in ("cpu", "network"):
            pattern = re.escape(PREFIX + metric + " usage matches rc=0x0 samples=") + r"(\d+)/\d+"
            matches = [match for line in steps if (match := re.fullmatch(pattern, line))]
            passed &= bool(matches) and (not args.require_usage_data or int(matches[0][1]) > 0)
    if args.lifecycle:
        passed &= all(any(line.startswith(PREFIX + step + " rc=0x0 status=0 ") for line in steps)
                      for step in ("start", "stop"))
        passed &= sum(line.startswith(PREFIX + "state matches rc=0x0 ") for line in steps) == 2
        if args.restart:
            restart = "reboot" if args.provider == "aws" else "reset"
            passed &= any(line.startswith(PREFIX + restart + " rc=0x0 status=0 ") for line in steps)
    else:
        passed &= any(line.startswith(PREFIX + "serial-only ") for line in steps)
    serial_reads = sum(line.startswith(PREFIX + "serial rc=0x0 status=0 http=200") for line in steps)
    passed &= serial_reads == (2 if args.provider == "gcp" else 1)
    if not passed:
        if not steps:
            print("\n".join(output.splitlines()[-30:]))
        return False
    return True


def main():
    args = arguments()
    with tempfile.TemporaryDirectory(prefix="horizon-vm-live-") as directory:
        work = Path(directory)
        log = args.log or work / "qemu.log"
        image = stage_image(args, work)
        try:
            passed = check_report(args, boot(args, image, log))
        except KeyboardInterrupt:
            passed = False
        if args.log:
            print(f"QEMU log saved to {log}")
        if not passed:
            message = "VM live test failed or timed out."
            if args.lifecycle:
                message += " Check the target VM’s state and stop it if needed."
            raise SystemExit(message)


if __name__ == "__main__":
    main()
