#!/usr/bin/env python3
"""Test direct SNS HTTPS delivery to production Horizon modules on EC2.

Creates disposable EC2/EBS/IAM/SNS/SQS/EIP resources. A temporary Ubuntu helper
obtains a publicly trusted short-lived IP certificate; the EIP is then moved to
Horizon. No proxy or message relay participates in the SNS-to-Horizon test.
Requires boto3, certbot >=5.3, ssh, and configs/aws-sns-ec2-test.conf built.
"""
import argparse
import base64
import concurrent.futures
import hashlib
import http.client
import json
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.request
import uuid

import boto3
from botocore.exceptions import ClientError

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--region", default=boto3.Session().region_name)
parser.add_argument("--image", type=Path, default=ROOT / "build/os/aws-sns-ec2-test/disk.img")
args = parser.parse_args()
if not ssl.HAS_TLSv1_3:
    parser.error("Python must support TLS 1.3")
if not args.image.is_file():
    parser.error("Build the guest image first")
session = boto3.Session(region_name=args.region)
ec2, ebs, iam, sns, sqs = [
    session.client(service) for service in ("ec2", "ebs", "iam", "sns", "sqs")
]
name = "horizon-sns-ec2-" + uuid.uuid4().hex[:10]
work = ROOT / "build/aws-messaging-live" / name
work.mkdir(mode=0o700, parents=True)
temporary = Path(tempfile.mkdtemp(prefix="horizon-sns-ec2-"))
state = {"name": name, "region": args.region}
image = work / "disk.img"
certificate, private_key = temporary / "cert.pem", temporary / "key.pem"


def save():
    (work / "state.json").write_text(json.dumps(state, indent=2))


def log(message):
    print(message, flush=True)


def wait_for(label, action, timeout=180, delay=3):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            result = action()
            if result:
                return result
        except Exception as error:
            last = error
        time.sleep(delay)
    raise RuntimeError(label + " timed out" + (": " + str(last) if last else ""))


def ssh(command, *, input=None, timeout=300):
    return subprocess.run(
        [
            "ssh",
            "-i",
            str(temporary / "ssh_key"),
            "-o",
            "StrictHostKeyChecking=accept-new",
            "-o",
            "UserKnownHostsFile=" + str(temporary / "known_hosts"),
            "-o",
            "ConnectTimeout=5",
            "-o",
            "BatchMode=yes",
            "ubuntu@" + state["public_ip"],
            command,
        ],
        input=input,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout,
    )


def boot(ami, kind, profile=False):
    options = dict(
        ImageId=ami,
        InstanceType="t4g.micro",
        MinCount=1,
        MaxCount=1,
        ClientToken=name + "-" + kind,
        MetadataOptions={
            "HttpTokens": "required",
            "HttpEndpoint": "enabled",
            "HttpPutResponseHopLimit": 1,
        },
        NetworkInterfaces=[
            {
                "DeviceIndex": 0,
                "SubnetId": subnet,
                "Groups": [state["security_group"]],
                "AssociatePublicIpAddress": True,
            }
        ],
        TagSpecifications=[
            {"ResourceType": "instance", "Tags": [{"Key": "Name", "Value": name + "-" + kind}]}
        ],
    )
    if profile:
        options["IamInstanceProfile"] = {"Name": name}
    else:
        options["KeyName"] = name
    instance = ec2.run_instances(**options)["Instances"][0]["InstanceId"]
    state[kind] = instance
    save()
    ec2.get_waiter("instance_running").wait(
        InstanceIds=[instance], WaiterConfig={"Delay": 3, "MaxAttempts": 60}
    )
    association = ec2.associate_address(
        InstanceId=instance, AllocationId=state["allocation"], AllowReassociation=True
    )
    state["association"] = association["AssociationId"]
    save()
    log("Booted " + kind + " " + instance)
    return instance


def request(path, body, headers=None):
    connection = http.client.HTTPSConnection(
        state["public_ip"], context=ssl.create_default_context(), timeout=10
    )
    try:
        connection.request(
            "POST", path, json.dumps(body).encode(), headers or {"Content-Type": "application/json"}
        )
        response = connection.getresponse()
        status = response.status
        response.read()
        return status
    finally:
        connection.close()


def cleanup():
    errors = []

    def attempt(label, operation):
        try:
            operation()
            log("Removed " + label)
        except Exception as error:
            errors.append(label + ": " + str(error))
            log("Cleanup error " + label + ": " + str(error))

    if certificate.exists() and private_key.exists():

        def revoke():
            result = subprocess.run(
                [
                    str(Path(sys.executable).with_name("certbot")),
                    "revoke",
                    "--non-interactive",
                    "--no-delete-after-revoke",
                    "--cert-path",
                    str(certificate),
                    "--key-path",
                    str(private_key),
                    "--reason",
                    "cessationofoperation",
                    "--config-dir",
                    str(temporary / "acme-config"),
                    "--work-dir",
                    str(temporary / "acme-work"),
                    "--logs-dir",
                    str(temporary / "acme-logs"),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
            )
            (work / "certificate-revocation.log").write_bytes(result.stdout)
            if result.returncode:
                raise RuntimeError("Certificate revocation failed; see certificate-revocation.log")

        attempt("public IP certificate (revoked)", revoke)
    instances = [state[k] for k in ("helper", "guest") if state.get(k)]
    if instances:
        attempt(
            "instances",
            lambda: ec2.terminate_instances(InstanceIds=instances, Force=True, SkipOsShutdown=True),
        )
        attempt(
            "instance termination wait",
            lambda: ec2.get_waiter("instance_terminated").wait(
                InstanceIds=instances, WaiterConfig={"Delay": 5, "MaxAttempts": 60}
            ),
        )
    if state.get("allocation"):

        def release():
            address = ec2.describe_addresses(AllocationIds=[state["allocation"]])["Addresses"][0]
            if address.get("AssociationId"):
                ec2.disassociate_address(AssociationId=address["AssociationId"])
            ec2.release_address(AllocationId=state["allocation"])

        attempt("Elastic IP", release)
    if state.get("image"):
        attempt("AMI", lambda: ec2.deregister_image(ImageId=state["image"]))
    if state.get("snapshot"):
        attempt("snapshot", lambda: ec2.delete_snapshot(SnapshotId=state["snapshot"]))
    if state.get("security_group"):
        attempt(
            "security group", lambda: ec2.delete_security_group(GroupId=state["security_group"])
        )
    if state.get("key_pair"):
        attempt("SSH key pair", lambda: ec2.delete_key_pair(KeyName=name))
    if state.get("profile_attached"):
        attempt(
            "role from profile",
            lambda: iam.remove_role_from_instance_profile(InstanceProfileName=name, RoleName=name),
        )
    if state.get("profile"):
        attempt("instance profile", lambda: iam.delete_instance_profile(InstanceProfileName=name))
    if state.get("policy"):
        attempt("role policy", lambda: iam.delete_role_policy(RoleName=name, PolicyName="sns-test"))
    if state.get("role"):
        attempt("IAM role", lambda: iam.delete_role(RoleName=name))
    if state.get("topic"):
        attempt("SNS topic", lambda: sns.delete_topic(TopicArn=state["topic"]))
    if state.get("queue"):
        attempt("capture SQS queue", lambda: sqs.delete_queue(QueueUrl=state["queue"]))
    image.unlink(missing_ok=True)
    shutil.rmtree(temporary)
    state["cleanup_errors"] = errors
    save()
    if errors:
        raise RuntimeError("Cleanup incomplete: " + "; ".join(errors))


save()
try:
    topic = sns.create_topic(Name=name)["TopicArn"]
    state["topic"] = topic
    save()
    sns.set_topic_attributes(TopicArn=topic, AttributeName="SignatureVersion", AttributeValue="2")
    # Capture one real signed envelope before subscribing the guest; use it only
    # to construct tampered requests. The accepted deliveries come directly from SNS.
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
            "data": base64.b64encode(b"\0\xffSQS\0\x80").decode(),
            "attributes": {"event": "live-aws", "unicode": "☃"},
        }
    )
    sns.publish(TopicArn=topic, Message=message)
    captured = sqs.receive_message(QueueUrl=queue, WaitTimeSeconds=20)["Messages"][0]
    signed = json.loads(captured["Body"])
    sqs.delete_message(QueueUrl=queue, ReceiptHandle=captured["ReceiptHandle"])
    (work / "notification.json").write_text(json.dumps(signed, indent=2))
    address = ec2.allocate_address(Domain="vpc")
    state.update(allocation=address["AllocationId"], public_ip=address["PublicIp"])
    save()
    vpc = ec2.describe_vpcs(Filters=[{"Name": "is-default", "Values": ["true"]}])["Vpcs"][0][
        "VpcId"
    ]
    subnet = ec2.describe_subnets(Filters=[{"Name": "vpc-id", "Values": [vpc]}])["Subnets"][0][
        "SubnetId"
    ]
    state["security_group"] = ec2.create_security_group(
        GroupName=name, Description="Disposable SNS direct HTTPS test", VpcId=vpc
    )["GroupId"]
    save()
    source_ip = (
        urllib.request.urlopen("https://checkip.amazonaws.com", timeout=10).read().decode().strip()
    )
    ec2.authorize_security_group_ingress(
        GroupId=state["security_group"],
        IpPermissions=[
            {
                "IpProtocol": "tcp",
                "FromPort": 22,
                "ToPort": 22,
                "IpRanges": [{"CidrIp": source_ip + "/32"}],
            },
            {
                "IpProtocol": "tcp",
                "FromPort": 80,
                "ToPort": 80,
                "IpRanges": [{"CidrIp": "0.0.0.0/0"}],
            },
            {
                "IpProtocol": "tcp",
                "FromPort": 443,
                "ToPort": 443,
                "IpRanges": [{"CidrIp": "0.0.0.0/0"}],
            },
        ],
    )
    subprocess.run(
        ["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(temporary / "ssh_key")],
        check=True,
    )
    ec2.import_key_pair(KeyName=name, PublicKeyMaterial=(temporary / "ssh_key.pub").read_bytes())
    state["key_pair"] = name
    save()
    images = ec2.describe_images(
        Owners=["099720109477"],
        Filters=[
            {
                "Name": "name",
                "Values": ["ubuntu/images/hvm-ssd-gp3/ubuntu-noble-24.04-arm64-server-*"],
            },
            {"Name": "state", "Values": ["available"]},
        ],
    )["Images"]
    helper_ami = max(images, key=lambda image: image["CreationDate"])["ImageId"]
    boot(helper_ami, "helper")
    wait_for("SSH helper", lambda: ssh("true", timeout=8).returncode == 0, timeout=180)
    log("Obtaining publicly trusted IP certificate for " + state["public_ip"])
    bootstrap = (
        "set -eu\nexport DEBIAN_FRONTEND=noninteractive\napt-get update -qq\napt-get install -y -qq python3-venv\n"
        "python3 -m venv /opt/acme\n/opt/acme/bin/pip -q install 'certbot>=5.3'\n"
        "/opt/acme/bin/certbot certonly --standalone --non-interactive --agree-tos --register-unsafely-without-email "
        "--preferred-profile shortlived --key-type rsa --rsa-key-size 2048 --ip-address "
        + state["public_ip"]
        + "\n"
    )
    result = ssh("sudo bash -s", input=bootstrap.encode(), timeout=420)
    (work / "certificate-bootstrap.log").write_bytes(result.stdout + result.stderr)
    if result.returncode:
        raise RuntimeError("Certificate bootstrap failed; see certificate-bootstrap.log")
    for target, remote in [(certificate, "fullchain.pem"), (private_key, "privkey.pem")]:
        result = ssh("sudo cat /etc/letsencrypt/live/" + state["public_ip"] + "/" + remote)
        if result.returncode:
            raise RuntimeError("Cannot retrieve certificate material")
        target.write_bytes(result.stdout)
        target.chmod(0o600)
    log("Public IP certificate issued")
    iam.create_role(
        RoleName=name,
        AssumeRolePolicyDocument=json.dumps(
            {
                "Version": "2012-10-17",
                "Statement": [
                    {
                        "Effect": "Allow",
                        "Principal": {"Service": "ec2.amazonaws.com"},
                        "Action": "sts:AssumeRole",
                    }
                ],
            }
        ),
    )
    state["role"] = name
    save()
    iam.put_role_policy(
        RoleName=name,
        PolicyName="sns-test",
        PolicyDocument=json.dumps(
            {
                "Version": "2012-10-17",
                "Statement": [
                    {"Effect": "Allow", "Action": "sns:ConfirmSubscription", "Resource": topic}
                ],
            }
        ),
    )
    state["policy"] = True
    save()
    iam.create_instance_profile(InstanceProfileName=name)
    state["profile"] = True
    save()
    iam.add_role_to_instance_profile(InstanceProfileName=name, RoleName=name)
    state["profile_attached"] = True
    save()
    endpoint = "https://" + state["public_ip"] + "/api/v1/messaging/jobs"
    gcp_audience = "https://" + state["public_ip"] + "/api/v1/messaging/gcp"
    system = temporary / "system"
    gateway = system / "api_gateway"
    messaging = system / "messaging"
    gateway.mkdir(parents=True)
    messaging.mkdir()
    shutil.copyfile(certificate, gateway / "cert.pem")
    shutil.copyfile(private_key, gateway / "key.pem")
    (gateway / "config.json").write_text(
        json.dumps(
            {
                "version": 1,
                "https": {
                    "port": 443,
                    "bind": "primary",
                    "host": state["public_ip"],
                    "certificate": "cert.pem",
                    "private_key": "key.pem",
                },
            }
        )
    )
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
                    },
                    "gcp": {
                        "provider": "gcp",
                        "mode": "push",
                        "subscription": "projects/example/subscriptions/jobs",
                        "push": {
                            "path": "/api/v1/messaging/gcp",
                            "audience": gcp_audience,
                            "service_account_email": "push-test@example.iam.gserviceaccount.com",
                        },
                    },
                },
            }
        )
    )
    shutil.copyfile(args.image, image)
    image.chmod(0o600)
    subprocess.run(
        ["python3", str(ROOT / "scripts/hzdisk.py"), "put", str(image), "SYSTEM", str(system), "/"],
        check=True,
    )
    # Publish the nonzero disk blocks as a bootable EBS snapshot.
    snap = ebs.start_snapshot(
        VolumeSize=1, Description=name, Tags=[{"Key": "Name", "Value": name}]
    )["SnapshotId"]
    state["snapshot"] = snap
    save()
    blocks = []
    with image.open("rb") as f:
        index = 0
        while True:
            block = f.read(524288)
            if not block:
                break
            block = block.ljust(524288, b"\0")
            if block.strip(b"\0"):
                blocks.append((index, block))
            index += 1
    log("Uploading " + str(len(blocks)) + " nonzero snapshot blocks")

    def put(item):
        index, block = item
        ebs.put_snapshot_block(
            SnapshotId=snap,
            BlockIndex=index,
            BlockData=block,
            DataLength=len(block),
            Checksum=base64.b64encode(hashlib.sha256(block).digest()).decode(),
            ChecksumAlgorithm="SHA256",
        )

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        list(pool.map(put, blocks))
    ebs.complete_snapshot(SnapshotId=snap, ChangedBlocksCount=len(blocks))
    log("Waiting for snapshot " + snap)
    ec2.get_waiter("snapshot_completed").wait(
        SnapshotIds=[snap], WaiterConfig={"Delay": 5, "MaxAttempts": 120}
    )
    ami = ec2.register_image(
        Name=name,
        Architecture="arm64",
        RootDeviceName="/dev/sda1",
        VirtualizationType="hvm",
        EnaSupport=True,
        BootMode="uefi",
        BlockDeviceMappings=[
            {
                "DeviceName": "/dev/sda1",
                "Ebs": {
                    "SnapshotId": snap,
                    "VolumeSize": 1,
                    "VolumeType": "gp3",
                    "DeleteOnTermination": True,
                },
            }
        ],
    )["ImageId"]
    state["image"] = ami
    save()

    ec2.revoke_security_group_ingress(
        GroupId=state["security_group"],
        IpPermissions=[
            {
                "IpProtocol": "tcp",
                "FromPort": 22,
                "ToPort": 22,
                "IpRanges": [{"CidrIp": source_ip + "/32"}],
            },
            {
                "IpProtocol": "tcp",
                "FromPort": 80,
                "ToPort": 80,
                "IpRanges": [{"CidrIp": "0.0.0.0/0"}],
            },
        ],
    )
    instance = boot(ami, "guest", profile=True)

    def consumer_ready():
        output = ec2.get_console_output(InstanceId=instance, Latest=True).get("Output", "")
        (work / "serial.log").write_text(output)
        return "[messaging_test] READY push consumer" in output

    log("Waiting for the real guest consumer to start")
    wait_for("guest consumer startup", consumer_ready, timeout=180)
    log("Waiting for public gateway and synchronized network time")
    wait_for("public gateway", lambda: request("/api/v1/messaging/jobs", {}) == 400, timeout=180)
    log("Verified public HTTPS with normal CA trust and IP hostname validation")
    headers = {
        "Content-Type": "application/json",
        "x-amz-sns-message-type": signed["Type"],
        "x-amz-sns-topic-arn": topic,
        "x-amz-sns-message-id": signed["MessageId"],
    }
    assert request("/api/v1/messaging/jobs", {"Type": "Notification"}) == 400
    tampered = dict(signed, Message=message.replace("live-aws", "evil-aws"))
    status = wait_for(
        "AWS signature verifier",
        lambda: (
            s
            if (s := request("/api/v1/messaging/jobs", tampered, headers)) not in (400, 503)
            else None
        ),
        timeout=30,
    )
    assert status == 403, status
    state["aws_forged_rejected"] = True
    save()
    gcp_body = {
        "subscription": "projects/example/subscriptions/jobs",
        "message": {"messageId": "forged", "data": base64.b64encode(b"forged").decode()},
    }
    assert request("/api/v1/messaging/gcp", gcp_body) == 401
    jwks = json.load(
        urllib.request.urlopen("https://www.googleapis.com/oauth2/v3/certs", timeout=10)
    )
    key = next(key for key in jwks["keys"] if key["alg"] == "RS256")
    encode = (
        lambda value: base64.urlsafe_b64encode(json.dumps(value, separators=(",", ":")).encode())
        .decode()
        .rstrip("=")
    )
    now = int(time.time())
    claims = {
        "iss": "https://accounts.google.com",
        "aud": gcp_audience,
        "email": "push-test@example.iam.gserviceaccount.com",
        "email_verified": True,
        "iat": now,
        "exp": now + 3600,
    }
    signature = (
        base64.urlsafe_b64encode(bytes(len(base64.urlsafe_b64decode(key["n"] + "=="))))
        .decode()
        .rstrip("=")
    )
    token = encode({"alg": "RS256", "kid": key["kid"]}) + "." + encode(claims) + "." + signature
    status = wait_for(
        "Google signature verifier",
        lambda: (
            s
            if (
                s := request(
                    "/api/v1/messaging/gcp",
                    gcp_body,
                    {"Content-Type": "application/json", "Authorization": "Bearer " + token},
                )
            )
            != 503
            else None
        ),
        timeout=30,
    )
    assert status == 403, status
    state["gcp_forged_rejected"] = True
    save()
    log(
        "Rejected unsigned SNS input, tampered SNS signature, missing GCP token and forged GCP signature"
    )
    subscription = sns.subscribe(
        TopicArn=topic,
        Protocol="https",
        Endpoint=endpoint,
        ReturnSubscriptionArn=True,
        Attributes={
            "DeliveryPolicy": json.dumps(
                {
                    "healthyRetryPolicy": {
                        "minDelayTarget": 1,
                        "maxDelayTarget": 2,
                        "numRetries": 5,
                        "numNoDelayRetries": 0,
                        "numMinDelayRetries": 0,
                        "numMaxDelayRetries": 0,
                        "backoffFunction": "linear",
                    }
                }
            )
        },
    )["SubscriptionArn"]
    state["subscription"] = subscription
    save()
    attributes = wait_for(
        "automatic SNS confirmation",
        lambda: (
            a
            if (
                a := sns.get_subscription_attributes(SubscriptionArn=subscription)["Attributes"]
            ).get("PendingConfirmation")
            == "false"
            else None
        ),
        timeout=180,
    )
    assert attributes.get("ConfirmationWasAuthenticated") == "true", attributes
    state["confirmation_passed"] = True
    save()
    log("SNS confirmed the real HTTPS subscription using the EC2 instance identity")
    first = sns.publish(TopicArn=topic, Message=message)["MessageId"]
    state["first_message_id"] = first
    save()
    time.sleep(5)
    second = sns.publish(TopicArn=topic, Message=message)["MessageId"]
    state["second_message_id"] = second
    save()

    def completion():
        output = ec2.get_console_output(InstanceId=instance, Latest=True).get("Output", "")
        (work / "serial.log").write_text(output)
        if "[messaging_test] COMPLETE" in output:
            return output
        return None

    output = wait_for("guest delivery and redelivery", completion, timeout=240, delay=10)
    log("\n".join(line for line in output.splitlines() if "[messaging" in line))
    assert "[messaging_test] COMPLETE failures=0" in output
    state["passed"] = True
    save()
    log(
        "Direct SNS-to-EC2 HTTPS confirmation, delivery, Ack/Nack/redelivery and forged-request checks passed"
    )
finally:
    if state.get("guest"):
        try:
            output = ec2.get_console_output(InstanceId=state["guest"], Latest=True).get(
                "Output", ""
            )
            if output:
                (work / "serial.log").write_text(output)
        except Exception:
            pass
    cleanup()
