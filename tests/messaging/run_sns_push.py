#!/usr/bin/env python3
"""Relay a real SNS-signed SQS envelope through the production HTTPS push gateway.

This exercises SNS signature/certificate verification and guest IPC settlement,
without requiring a public DNS name or issuing a publicly trusted gateway cert.
AWS delivers to a disposable SQS queue; this runner relays the unchanged signed
body over verified local HTTPS. It does not test AWS-to-guest public ingress.
"""
import argparse
import base64
import http.client
import json
from pathlib import Path
import shutil
import ssl
import subprocess
import tempfile
import time
import uuid

import boto3

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--region", default=boto3.Session().region_name)
parser.add_argument("--firmware", default="/opt/homebrew/share/qemu/edk2-aarch64-code.fd")
parser.add_argument("--image", type=Path, default=ROOT / "build/os/aws-sns-push-test/disk.img")
args = parser.parse_args()
if not ssl.HAS_TLSv1_3:
    parser.error("this TLS 1.3 gateway test requires a Python built with TLS 1.3 support")
session = boto3.Session(region_name=args.region)
sns, sqs = session.client("sns"), session.client("sqs")
name = "horizon-sns-push-" + uuid.uuid4().hex[:10]
work = ROOT / "build/aws-messaging-live" / name
work.mkdir(parents=True)
state = {"name": name, "region": args.region}


def save():
    (work / "state.json").write_text(json.dumps(state, indent=2))


def request(port, body, context=None):
    headers = {
        "x-amz-sns-message-type": body["Type"],
        "x-amz-sns-topic-arn": body["TopicArn"],
        "x-amz-sns-message-id": body["MessageId"],
        "Content-Type": "text/plain; charset=UTF-8",
    }
    connection = (
        http.client.HTTPSConnection("127.0.0.1", port, context=context, timeout=8)
        if context
        else http.client.HTTPConnection("127.0.0.1", port, timeout=8)
    )
    try:
        connection.request("POST", "/api/v1/messaging/jobs", json.dumps(body).encode(), headers)
        reply = connection.getresponse()
        status = reply.status
        reply.read()
        return status
    finally:
        connection.close()


try:
    topic = sns.create_topic(Name=name)["TopicArn"]
    state["topic"] = topic
    save()
    sns.set_topic_attributes(TopicArn=topic, AttributeName="SignatureVersion", AttributeValue="2")
    queue = sqs.create_queue(QueueName=name)["QueueUrl"]
    state["queue"] = queue
    save()
    arn = sqs.get_queue_attributes(QueueUrl=queue, AttributeNames=["QueueArn"])["Attributes"][
        "QueueArn"
    ]
    sqs.set_queue_attributes(
        QueueUrl=queue,
        Attributes={
            "Policy": json.dumps(
                {
                    "Version": "2012-10-17",
                    "Statement": [
                        {
                            "Effect": "Allow",
                            "Principal": {"Service": "sns.amazonaws.com"},
                            "Action": "sqs:SendMessage",
                            "Resource": arn,
                            "Condition": {"ArnEquals": {"aws:SourceArn": topic}},
                        }
                    ],
                }
            )
        },
    )
    sns.subscribe(TopicArn=topic, Protocol="sqs", Endpoint=arn)
    message = json.dumps(
        {
            "kumo_messaging": 1,
            "data": base64.b64encode(b"\x00\xffSQS\x00\x80").decode(),
            "attributes": {"event": "live-aws", "unicode": "☃"},
        }
    )
    sns.publish(TopicArn=topic, Message=message, Subject="Real SNS signature test")
    messages = sqs.receive_message(QueueUrl=queue, WaitTimeSeconds=20).get("Messages", [])
    assert len(messages) == 1, "SNS did not deliver to the capture queue"
    body = json.loads(messages[0]["Body"])
    assert "Signature" in body and "SigningCertURL" in body, sorted(body)
    (work / "notification.json").write_text(json.dumps(body, indent=2))
    sqs.delete_message(QueueUrl=queue, ReceiptHandle=messages[0]["ReceiptHandle"])
    print("Captured real SNS signed notification, version=" + body["SignatureVersion"], flush=True)
    with tempfile.TemporaryDirectory(prefix="horizon-sns-push-") as temporary:
        temp = Path(temporary)
        image = temp / "disk.img"
        shutil.copyfile(args.image, image)
        system = temp / "system"
        gateway, messaging = system / "api_gateway", system / "messaging"
        gateway.mkdir(parents=True)
        messaging.mkdir()
        (messaging / "config.json").write_text(
            json.dumps(
                {
                    "version": 1,
                    "push_enabled": True,
                    "subscriptions": {
                        "jobs": {
                            "provider": "aws",
                            "mode": "push",
                            "subscription": topic,
                            "push": {"path": "/api/v1/messaging/jobs"},
                        }
                    },
                }
            )
        )
        (gateway / "config.json").write_text(
            json.dumps(
                {
                    "version": 1,
                    "http": {"port": 29317, "bind": "primary"},
                    "https": {
                        "port": 29318,
                        "bind": "primary",
                        "certificate": "cert.pem",
                        "private_key": "key.pem",
                    },
                }
            )
        )
        subprocess.run(
            [
                "openssl",
                "req",
                "-x509",
                "-newkey",
                "rsa:2048",
                "-nodes",
                "-keyout",
                str(gateway / "key.pem"),
                "-out",
                str(gateway / "cert.pem"),
                "-days",
                "2",
                "-subj",
                "/CN=127.0.0.1",
                "-addext",
                "subjectAltName=IP:127.0.0.1",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
        )
        subprocess.run(
            [
                "python3",
                str(ROOT / "scripts/hzdisk.py"),
                "put",
                str(image),
                "SYSTEM",
                str(system),
                "/",
            ],
            check=True,
        )
        context = ssl.create_default_context(cafile=str(gateway / "cert.pem"))
        command = [
            "qemu-system-aarch64",
            "-machine",
            "virt,gic-version=3",
            "-cpu",
            "cortex-a57",
            "-smp",
            "4",
            "-m",
            "4G",
            "-device",
            "virtio-rng-pci",
            "-bios",
            args.firmware,
            "-drive",
            f"file={image},if=none,id=nvme0,format=raw",
            "-device",
            "nvme,drive=nvme0,serial=horizon0",
            "-netdev",
            "user,id=net0,hostfwd=tcp:127.0.0.1:29317-:29317,hostfwd=tcp:127.0.0.1:29318-:29318",
            "-device",
            "virtio-net-pci,netdev=net0",
            "-display",
            "none",
            "-serial",
            "stdio",
        ]
        log_path = work / "push-serial.log"
        with log_path.open("wb") as output:
            process = subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT
            )
            try:
                deadline = time.monotonic() + 120
                while time.monotonic() < deadline:
                    log = log_path.read_text(errors="replace")
                    if all(
                        marker in log
                        for marker in [
                            "READY push consumer",
                            "push routes registered",
                            "network time set",
                        ]
                    ):
                        break
                    if process.poll() is not None:
                        raise RuntimeError("Guest exited")
                    time.sleep(0.25)
                else:
                    raise RuntimeError("Guest did not become ready")
                assert request(29317, body) == 403, "HTTP ingress accepted SNS"
                invalid = dict(body, TopicArn=topic + "-wrong")
                assert request(29318, invalid, context) == 400, "wrong topic accepted"
                invalid = dict(body, SigningCertURL="https://example.com/evil.pem")
                assert request(29318, invalid, context) == 400, "untrusted certificate URL accepted"
                invalid = dict(body, Subject="tampered")
                for _ in range(5):
                    status = request(29318, invalid, context)
                    if status != 503:
                        break
                    time.sleep(0.5)
                assert status == 403, "invalid signature returned " + str(status)
                print(
                    "Rejected HTTP, wrong topic, untrusted certificate URL and tampered signature",
                    flush=True,
                )
                for expected in (204, 503, 204):
                    status = request(29318, body, context)
                    assert status == expected, (expected, status)
                    print("Signed notification settlement HTTP " + str(status), flush=True)
                deadline = time.monotonic() + 10
                while (
                    time.monotonic() < deadline
                    and "[messaging_test] COMPLETE" not in log_path.read_text(errors="replace")
                ):
                    time.sleep(0.1)
                log = log_path.read_text(errors="replace")
                print(
                    "\n".join(line for line in log.splitlines() if "[messaging" in line), flush=True
                )
                assert "[messaging_test] COMPLETE failures=0" in log
                state["passed"] = True
                save()
            finally:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
finally:
    errors = []
    for key, remove in [
        ("topic", lambda: sns.delete_topic(TopicArn=state["topic"])),
        ("queue", lambda: sqs.delete_queue(QueueUrl=state["queue"])),
    ]:
        if key in state:
            try:
                remove()
                print("Removed " + key, flush=True)
            except Exception as error:
                errors.append(key + ": " + str(error))
    state["cleanup_errors"] = errors
    save()
    if errors:
        raise RuntimeError(errors)
