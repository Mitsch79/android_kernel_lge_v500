#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare the V500 ACK source used by the normal Lineage kernel build."""
import argparse
import base64
import fcntl
import hashlib
from pathlib import Path
import subprocess
import tempfile
import urllib.request

ACK = "b07b626eb82251b596ef1812adf7c33ad6e4f16e"
FIRMWARE_COMMIT = "5bc5868b7ee5a243abdd73cfcd3bbf7166f4f42f"
FIRMWARE_SHA256 = {
    "a300_pm4.fw": "f78c57e879e96a2c0ceeea31dbd30f7f1d4526f9c876e80481c654f08daaecd3",
    "a300_pfp.fw": "b6e66400d46d52dc343d370b94362d564a765994bda47dc026961dd47a9ca7a9",
}
PORT = Path(__file__).resolve().parent


def git(directory, *args):
    return subprocess.check_output(["git", "-C", directory, *args]).decode().strip()


def firmware_contents(name, firmware_dir):
    if firmware_dir:
        content = (firmware_dir / name).read_bytes()
    else:
        base = "https://kernel.googlesource.com/pub/scm/linux/kernel/git/firmware/linux-firmware/+"
        with urllib.request.urlopen(f"{base}/{FIRMWARE_COMMIT}/qcom/{name}?format=TEXT", timeout=60) as response:
            content = base64.b64decode(response.read(), validate=True)
    if hashlib.sha256(content).hexdigest() != FIRMWARE_SHA256[name]:
        raise ValueError(f"Adreno firmware digest mismatch: {name}")
    return content


def peripheral_firmware(directory, source=None):
    for row in (PORT / "peripheral-firmware.sha256").read_text().splitlines():
        digest, name = row.split()
        destination = directory / "firmware" / name
        data = ((source / name) if source else destination).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"V500 peripheral firmware mismatch: {name}")
        if source:
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)


def verify(directory):
    peripheral_firmware(directory)
    tree = (PORT / "kernel.tree").read_text().strip()
    if git(directory, "rev-parse", "HEAD") != ACK or git(directory, "write-tree") != tree:
        raise ValueError(f"{directory} contains a different kernel checkout")
    git(directory, "diff-files", "--quiet")
    for name, digest in FIRMWARE_SHA256.items():
        data = (directory / "firmware/qcom" / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Incorrect firmware in prepared tree: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--android-top", type=Path, default=Path.cwd())
    parser.add_argument("--firmware-dir", type=Path, help="optional offline directory with both public a300*.fw files")
    parser.add_argument("--peripheral-firmware-dir", type=Path, help="directory with the verified V500 peripheral firmware set")
    args = parser.parse_args()
    top = args.android_top.resolve()
    upstream = top / "kernel/google/android14-6.1"
    target = top / "kernel/lge/v500"
    if git(upstream, "rev-parse", "HEAD") != ACK:
        raise ValueError("Sync the ACK revision pinned in the V500 manifest first")
    target.parent.mkdir(parents=True, exist_ok=True)
    with (target.parent / ".v500-kernel-prepare.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if target.exists():
            verify(target)
            print(f"Verified {target}")
            return
        with tempfile.TemporaryDirectory(dir=target.parent, prefix=".v500-source-") as temp:
            source = Path(temp) / "linux"
            # Local fetch works with both repo-managed shallow and full ACK checkouts.
            git(Path(temp), "init", "--quiet", str(source))
            git(source, "fetch", "--quiet", "--no-tags", "--depth=1", upstream.as_uri(), ACK)
            git(source, "checkout", "--quiet", "--detach", "FETCH_HEAD")
            for name in (PORT / "series").read_text().splitlines():
                git(source, "apply", "--index", "--whitespace=nowarn", str(PORT / name))
            fw = source / "firmware/qcom"
            fw.mkdir(parents=True, exist_ok=True)
            for name in FIRMWARE_SHA256:
                (fw / name).write_bytes(firmware_contents(name, args.firmware_dir))
            peripheral_firmware(source, args.peripheral_firmware_dir)
            verify(source)
            source.rename(target)
    print(f"Prepared {target}")


if __name__ == "__main__":
    main()
