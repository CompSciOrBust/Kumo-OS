#!/usr/bin/env python3
"""Generate disposable signed SNS fixtures; no AWS credentials or network required."""
import base64
import datetime
import json
from pathlib import Path
import subprocess
import sys
import time

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
key, cert = out / "key.pem", out / "cert.pem"
subprocess.run(
    [
        "openssl",
        "req",
        "-x509",
        "-newkey",
        "rsa:2048",
        "-nodes",
        "-keyout",
        str(key),
        "-out",
        str(cert),
        "-days",
        "2",
        "-subj",
        "/CN=SNS test fixture",
    ],
    check=True,
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)
now = int(time.time())
(out / "now.txt").write_text(str(now))
for version in (1, 2):
    for kind in ("Notification", "SubscriptionConfirmation", "UnsubscribeConfirmation"):
        message = {
            "Type": kind,
            "MessageId": "11111111-2222-3333-4444-555555555555",
            "TopicArn": "arn:aws:sns:us-east-1:123456789012:jobs",
            "Timestamp": datetime.datetime.fromtimestamp(now, datetime.timezone.utc).strftime(
                "%Y-%m-%dT%H:%M:%S.000Z"
            ),
            "SignatureVersion": str(version),
            "SigningCertURL": "https://sns.us-east-1.amazonaws.com/SimpleNotificationService-"
            + "a" * 32
            + ".pem",
            "Message": json.dumps(
                {
                    "kumo_messaging": 1,
                    "data": base64.b64encode(b"\x00\xffSNS\n").decode(),
                    "attributes": {"event": "fixture"},
                }
            ),
        }
        if kind == "Notification":
            message["Subject"] = "hello\nworld ☃"
            fields = ["Message", "MessageId", "Subject", "Timestamp", "TopicArn", "Type"]
        else:
            message.update(
                SubscribeURL="https://sns.us-east-1.amazonaws.com/?Action=ConfirmSubscription&Token=token",
                Token="token",
            )
            fields = [
                "Message",
                "MessageId",
                "SubscribeURL",
                "Timestamp",
                "Token",
                "TopicArn",
                "Type",
            ]
        canonical = "".join(k + "\n" + message[k] + "\n" for k in fields).encode()
        signature = subprocess.run(
            ["openssl", "dgst", "-sha1" if version == 1 else "-sha256", "-sign", str(key)],
            input=canonical,
            stdout=subprocess.PIPE,
            check=True,
        ).stdout
        message["Signature"] = base64.b64encode(signature).decode()
        (out / f"{kind}-{version}.json").write_text(json.dumps(message))
        if kind == "Notification":
            del message["Subject"]
            canonical = "".join(
                k + "\n" + message[k] + "\n" for k in fields if k != "Subject"
            ).encode()
            signature = subprocess.run(
                ["openssl", "dgst", "-sha1" if version == 1 else "-sha256", "-sign", str(key)],
                input=canonical,
                stdout=subprocess.PIPE,
                check=True,
            ).stdout
            message["Signature"] = base64.b64encode(signature).decode()
            (out / f"Notification-NoSubject-{version}.json").write_text(json.dumps(message))
key.unlink()
