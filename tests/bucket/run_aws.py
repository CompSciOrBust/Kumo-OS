#!/usr/bin/env python3
"""Boot the production bucket and metadata modules on a temporary EC2 t4g.micro.

Requires boto3, AWS credentials, a default VPC with internet access, and the image
built with configs/aws-bucket-test.conf. Creates billable temporary AWS resources
and removes them in finally; state and serial logs are retained under build/.
"""
import argparse
import base64
import concurrent.futures
import hashlib
import json
import time
import uuid

import boto3
from pathlib import Path

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--region", default=boto3.Session().region_name)
parser.add_argument("--image", type=Path, default=root / "build/os/aws-bucket-test/disk.img")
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
s3 = session.client("s3")
iam = session.client("iam")
name = "horizon-s3-test-" + uuid.uuid4().hex[:10]
work = root / "build/aws-bucket-live" / name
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
            lambda: iam.delete_role_policy(RoleName=name, PolicyName="bucket-test"),
        )

    if state.get("role"):
        attempt("IAM role", lambda: iam.delete_role(RoleName=name))

    if state.get("bucket"):

        def clear_bucket():
            for u in s3.list_multipart_uploads(Bucket=name).get("Uploads", []):
                s3.abort_multipart_upload(Bucket=name, Key=u["Key"], UploadId=u["UploadId"])
            for page in s3.get_paginator("list_objects_v2").paginate(Bucket=name):
                objs = [{"Key": o["Key"]} for o in page.get("Contents", [])]
                if objs:
                    s3.delete_objects(Bucket=name, Delete={"Objects": objs})
            s3.delete_bucket(Bucket=name)

        attempt("S3 bucket", clear_bucket)
    state["cleanup_errors"] = errors
    save()
    if errors:
        raise RuntimeError("Cleanup incomplete: " + "; ".join(errors))


save()
try:
    log("Creating temporary resources " + name)
    s3.create_bucket(
        **(
            {"Bucket": name}
            if region == "us-east-1"
            else {
                "Bucket": name,
                "CreateBucketConfiguration": {"LocationConstraint": region},
            }
        )
    )
    state["bucket"] = name
    save()
    s3.put_public_access_block(
        Bucket=name,
        PublicAccessBlockConfiguration={
            k: True
            for k in [
                "BlockPublicAcls",
                "IgnorePublicAcls",
                "BlockPublicPolicy",
                "RestrictPublicBuckets",
            ]
        },
    )
    s3.put_bucket_tagging(Bucket=name, Tagging={"TagSet": [{"Key": "Name", "Value": name}]})

    # Build the guest configuration without embedding any credentials.
    fixture = work / "bucket"
    fixture.mkdir(exist_ok=True)
    (fixture / "config.json").write_text(
        json.dumps(
            {
                "version": 1,
                "buckets": [
                    {
                        "name": "test",
                        "provider": "s3",
                        "bucket": name,
                        "region": region,
                        "credential": "aws",
                    }
                ],
                "credentials": [{"name": "aws", "type": "ec2_instance"}],
            }
        )
    )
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
            "/bucket",
        ],
        check=True,
    )

    # Limit the instance identity to this bucket and its test prefix.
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
        PolicyName="bucket-test",
        PolicyDocument=json.dumps(
            {
                "Version": "2012-10-17",
                "Statement": [
                    {
                        "Effect": "Allow",
                        "Action": ["s3:ListBucket", "s3:ListBucketMultipartUploads"],
                        "Resource": "arn:aws:s3:::" + name,
                    },
                    {
                        "Effect": "Allow",
                        "Action": [
                            "s3:GetObject",
                            "s3:PutObject",
                            "s3:DeleteObject",
                            "s3:AbortMultipartUpload",
                            "s3:ListMultipartUploadParts",
                        ],
                        "Resource": "arn:aws:s3:::" + name + "/codex-bucket-test/*",
                    },
                ],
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
        GroupName=name, Description="Temporary S3 test, no inbound access", VpcId=vpc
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
        TagSpecifications=[{"ResourceType": "instance", "Tags": [{"Key": "Name", "Value": name}]}],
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
            if any(x in l for x in ["[bucket", "[cloud", "panic", "FAIL", "Exception"])
        )
        if interesting != last:
            log(interesting[-5000:])
            last = interesting
        if "[bucket_test] COMPLETE" in output or "nothing started" in output:
            break
        time.sleep(10)
    success = "[bucket_test] COMPLETE failures=0" in output and "[bucket_test] FAIL" not in output
    state["passed"] = success
    save()
    remaining = s3.list_objects_v2(Bucket=name).get("KeyCount", 0)
    success = success and remaining == 0
    state["passed"] = success
    save()
    log("Test passed=" + str(success) + "; remaining objects=" + str(remaining))
    if not success:
        raise RuntimeError("Guest test did not pass; inspect " + str(work / "serial.log"))
finally:
    cleanup()
