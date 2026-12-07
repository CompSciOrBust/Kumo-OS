#!/usr/bin/env python3
"""Boot the production messaging and metadata modules on a temporary EC2 t4g.micro.

Requires boto3, AWS credentials, a default VPC with internet access, QEMU and UEFI
firmware, and images built with configs/aws-messaging-test.conf and
configs/aws-messaging-config-test.conf. Creates billable temporary AWS resources
and removes them in finally; state and serial logs are retained under build/.
"""
import argparse
import base64
import concurrent.futures
import hashlib
import json
import os
import time
import uuid

import boto3
from pathlib import Path

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--region", default=boto3.Session().region_name)
parser.add_argument("--image", type=Path, default=root / "build/os/aws-messaging-test/disk.img")
parser.add_argument(
    "--sns", action="store_true", help="Publish through SNS with raw SNS-to-SQS delivery"
)
parser.add_argument("--config-only", action="store_true", help="Skip the EC2 metadata test")
parser.add_argument("--firmware", default="/opt/homebrew/share/qemu/edk2-aarch64-code.fd")
parser.add_argument("--timeout", type=int, default=480)
args = parser.parse_args()
if not args.region:
    parser.error("set --region or configure an AWS default region")
if not args.image.is_file() or args.image.stat().st_size > 1024**3:
    parser.error("--image must be an existing disk image of at most 1 GiB")

region = args.region
session = boto3.Session(region_name=region)
ec2 = session.client("ec2")
ebs = session.client("ebs")
sqs = session.client("sqs")
sns = session.client("sns")
iam = session.client("iam")
name = "horizon-sqs-test-" + uuid.uuid4().hex[:10]
work = root / "build/aws-messaging-live" / name
work.mkdir(parents=True, exist_ok=True)
state = {"name": name, "region": region}


def save():
    (work / "state.json").write_text(json.dumps(state, indent=2))


def log(s):
    print(s, flush=True)


def cleanup():
    errors = []

    def attempt(label, fn):
        try:
            fn()
            log("Removed " + label)
        except Exception as e:
            errors.append(label + ": " + str(e))
            log("Cleanup error " + label + ": " + str(e))

    if state.get("instance"):
        attempt(
            "instance",
            lambda: ec2.terminate_instances(
                InstanceIds=[state["instance"]], Force=True, SkipOsShutdown=True
            ),
        )
        attempt(
            "instance termination wait",
            lambda: ec2.get_waiter("instance_terminated").wait(
                InstanceIds=[state["instance"]],
                WaiterConfig={"Delay": 5, "MaxAttempts": 60},
            ),
        )

    if state.get("image"):
        attempt("AMI", lambda: ec2.deregister_image(ImageId=state["image"]))

    if state.get("snapshot"):
        attempt("snapshot", lambda: ec2.delete_snapshot(SnapshotId=state["snapshot"]))

    if state.get("security_group"):
        attempt(
            "security group",
            lambda: ec2.delete_security_group(GroupId=state["security_group"]),
        )

    if state.get("profile_attached"):
        attempt(
            "role from profile",
            lambda: iam.remove_role_from_instance_profile(InstanceProfileName=name, RoleName=name),
        )

    if state.get("profile"):
        attempt(
            "instance profile",
            lambda: iam.delete_instance_profile(InstanceProfileName=name),
        )

    if state.get("policy"):
        attempt(
            "role policy",
            lambda: iam.delete_role_policy(RoleName=name, PolicyName="sqs-test"),
        )

    if state.get("role"):
        attempt("IAM role", lambda: iam.delete_role(RoleName=name))

    if state.get("access_key"):
        attempt(
            "test access key",
            lambda: iam.delete_access_key(UserName=name, AccessKeyId=state["access_key"]),
        )
    if state.get("user_policy"):
        attempt(
            "test user policy", lambda: iam.delete_user_policy(UserName=name, PolicyName="sqs-test")
        )
    if state.get("user"):
        attempt("test IAM user", lambda: iam.delete_user(UserName=name))
    if state.get("topic"):
        attempt("SNS topic", lambda: sns.delete_topic(TopicArn=state["topic"]))
    if state.get("queue"):
        attempt("SQS queue", lambda: sqs.delete_queue(QueueUrl=state["queue"]))
    state["cleanup_errors"] = errors
    save()
    if errors:
        raise RuntimeError("Cleanup incomplete: " + "; ".join(errors))


save()
try:
    log("Creating temporary resources " + name)
    queue = sqs.create_queue(QueueName=name, tags={"Name": name})["QueueUrl"]
    state["queue"] = queue
    save()
    queue_arn = sqs.get_queue_attributes(QueueUrl=queue, AttributeNames=["QueueArn"])["Attributes"][
        "QueueArn"
    ]
    publish_resource = queue
    statements = [
        {
            "Effect": "Allow",
            "Action": [
                "sqs:SendMessage",
                "sqs:ReceiveMessage",
                "sqs:DeleteMessage",
                "sqs:ChangeMessageVisibility",
            ],
            "Resource": queue_arn,
        }
    ]
    if args.sns:
        topic = sns.create_topic(Name=name)["TopicArn"]
        state["topic"] = topic
        save()
        sns.set_topic_attributes(
            TopicArn=topic, AttributeName="SignatureVersion", AttributeValue="2"
        )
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
                                "Resource": queue_arn,
                                "Condition": {"ArnEquals": {"aws:SourceArn": topic}},
                            }
                        ],
                    }
                )
            },
        )
        sns.subscribe(
            TopicArn=topic,
            Protocol="sqs",
            Endpoint=queue_arn,
            Attributes={"RawMessageDelivery": "true"},
        )
        publish_resource = topic
        statements.append({"Effect": "Allow", "Action": "sns:Publish", "Resource": topic})
    fixture = work / "messaging"
    fixture.mkdir(exist_ok=True)
    config = {
        "version": 1,
        "publishers": {"jobs": {"provider": "aws", "topic": publish_resource}},
        "subscriptions": {"jobs": {"provider": "aws", "mode": "pull", "subscription": queue}},
    }
    (fixture / "config.json").write_text(json.dumps(config))
    import subprocess

    image = work / "disk.img"
    import shutil

    shutil.copyfile(args.image, image)
    subprocess.run(
        [
            "python3",
            str(root / "scripts/hzdisk.py"),
            "put",
            str(image),
            "SYSTEM",
            str(fixture),
            "/messaging",
        ],
        check=True,
    )

    def remaining_messages():
        attrs = sqs.get_queue_attributes(
            QueueUrl=queue,
            AttributeNames=[
                "ApproximateNumberOfMessages",
                "ApproximateNumberOfMessagesNotVisible",
                "ApproximateNumberOfMessagesDelayed",
            ],
        )["Attributes"]
        return sum(int(v) for v in attrs.values())

    if not args.config_only:
        # Limit the test identity to the disposable queue.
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
            PolicyName="sqs-test",
            PolicyDocument=json.dumps(
                {
                    "Version": "2012-10-17",
                    "Statement": statements,
                }
            ),
        )
        state["policy"] = True
        save()
        iam.create_instance_profile(InstanceProfileName=name)
        state["profile"] = name
        save()
        iam.add_role_to_instance_profile(InstanceProfileName=name, RoleName=name)
        state["profile_attached"] = True
        save()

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

        # Boot one instance with IMDSv2 required and no inbound security-group rules.
        vpc = ec2.describe_vpcs(Filters=[{"Name": "is-default", "Values": ["true"]}])["Vpcs"][0][
            "VpcId"
        ]
        subnet = ec2.describe_subnets(Filters=[{"Name": "vpc-id", "Values": [vpc]}])["Subnets"][0][
            "SubnetId"
        ]
        sg = ec2.create_security_group(
            GroupName=name, Description="Temporary SQS test, no inbound access", VpcId=vpc
        )["GroupId"]
        state["security_group"] = sg
        save()
        instance = ec2.run_instances(
            ImageId=ami,
            InstanceType="t4g.micro",
            MinCount=1,
            MaxCount=1,
            ClientToken=name,
            IamInstanceProfile={"Name": name},
            MetadataOptions={
                "HttpTokens": "required",
                "HttpEndpoint": "enabled",
                "HttpPutResponseHopLimit": 1,
            },
            NetworkInterfaces=[
                {
                    "DeviceIndex": 0,
                    "SubnetId": subnet,
                    "Groups": [sg],
                    "AssociatePublicIpAddress": True,
                }
            ],
            TagSpecifications=[
                {"ResourceType": "instance", "Tags": [{"Key": "Name", "Value": name}]}
            ],
        )["Instances"][0]["InstanceId"]
        state["instance"] = instance
        save()
        log("Booting " + instance)

        deadline = time.monotonic() + args.timeout
        last = ""
        while time.monotonic() < deadline:
            try:
                output = ec2.get_console_output(InstanceId=instance, Latest=True).get("Output", "")
            except Exception:
                output = ""
            (work / "serial.log").write_text(output)
            interesting = "\n".join(
                l
                for l in output.splitlines()
                if any(x in l for x in ["[messaging", "[cloud", "panic", "FAIL", "Exception"])
            )
            if interesting != last:
                log(interesting[-5000:])
                last = interesting
            if "[messaging_test] COMPLETE" in output or "nothing started" in output:
                break
            time.sleep(10)
        success = (
            "[messaging_test] COMPLETE failures=0" in output
            and "[messaging_test] FAIL" not in output
        )
        state["passed"] = success
        save()
        # Queue counters are eventually consistent.
        remaining = remaining_messages()
        for _ in range(12):
            if remaining == 0:
                break
            time.sleep(5)
            remaining = remaining_messages()
        success = success and remaining == 0
        state["passed"] = success
        save()
        log("Test passed=" + str(success) + "; remaining messages=" + str(remaining))
        if not success:
            raise RuntimeError("Guest test did not pass; inspect " + str(work / "serial.log"))
    # Exercise configured keys with the production module in QEMU.
    # This disposable IAM user can access only the disposable queue.
    # This image omits cloud_metadata entirely, proving this source is independent.
    import tempfile

    with tempfile.TemporaryDirectory(prefix="horizon-sqs-config-") as temp:
        temp = Path(temp)
        iam.create_user(UserName=name)
        state["user"] = name
        save()
        iam.put_user_policy(
            UserName=name,
            PolicyName="sqs-test",
            PolicyDocument=json.dumps({"Version": "2012-10-17", "Statement": statements}),
        )
        state["user_policy"] = True
        save()
        credentials = iam.create_access_key(UserName=name)["AccessKey"]
        state["access_key"] = credentials["AccessKeyId"]
        save()
        config["credentials"] = {
            "test": {"type": "aws_credentials_file", "path": "system:/credentials/aws"}
        }
        config["publishers"]["jobs"]["credential"] = "test"
        config["subscriptions"]["jobs"]["credential"] = "test"
        system = temp / "system"
        local_fixture = system / "messaging"
        local_fixture.mkdir(mode=0o700, parents=True)
        keys = system / "credentials"
        keys.mkdir(mode=0o700)
        key_file = keys / "aws"
        with open(key_file, "x", opener=lambda path, flags: os.open(path, flags, 0o600)) as key:
            key.write(
                "[default]\n"
                f"aws_access_key_id = {credentials['AccessKeyId']}\n"
                f"aws_secret_access_key = {credentials['SecretAccessKey']}\n"
            )
        (local_fixture / "config.json").write_text(json.dumps(config))
        local_image = temp / "disk.img"
        shutil.copyfile(root / "build/os/aws-messaging-config-test/disk.img", local_image)
        local_image.chmod(0o600)
        subprocess.run(
            [
                "python3",
                str(root / "scripts/hzdisk.py"),
                "put",
                str(local_image),
                "SYSTEM",
                str(system),
                "/",
            ],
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
            f"file={local_image},if=none,id=nvme0,format=raw",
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
        log("Testing configured credentials in local QEMU")
        with (work / "config-serial.log").open("wb") as output_file:
            process = subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=output_file, stderr=subprocess.STDOUT
            )
            try:
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    output = (work / "config-serial.log").read_text(errors="replace")
                    if "[messaging_test] COMPLETE" in output or process.poll() is not None:
                        break
                    time.sleep(2)
            finally:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        output = (work / "config-serial.log").read_text(errors="replace")
        log("\n".join(line for line in output.splitlines() if "[messaging" in line))
        state["config_passed"] = "[messaging_test] COMPLETE failures=0" in output
        save()
        if not state["config_passed"]:
            raise RuntimeError("Configured-credential test failed")
    remaining = remaining_messages()
    for _ in range(12):
        if remaining == 0:
            break
        time.sleep(5)
        remaining = remaining_messages()
    state["remaining_messages"] = remaining
    save()
    if remaining:
        raise RuntimeError("Messages remain after configured-credential test")
    log("Requested credential modes passed against real SQS; queue empty")

finally:
    cleanup()
