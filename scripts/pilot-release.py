#!/usr/bin/env python3
"""Sign the pinned station firmware or the separate hardware rollback test."""

import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
INPUTS = {"nearic.bin", "bootloader/bootloader.bin", "partition_table/partition-table.bin",
          "ota_data_initial.bin", "flasher_args.json"}
OUTPUTS = ("bootloader.bin", "partition-table.bin", "ota-data.bin", "nearic.bin", "ota.json", "flash_args")
LIMIT = 12 * 1024 * 1024
ROLLBACK_MARKER = b"OTA rollback qualification: rejecting the pending image"
PILOT_PROFILE_MARKER = re.compile(rb"https://[!-~]{1,88}/box\x00")


def read_inputs(data, version, digest, target):
    if len(data) > LIMIT or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError("USB archive digest or size mismatch")
    prefix = f"inputs/{version}/"
    copied = set()
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for item in archive:
            if item.isdir() or item.name == "SHA256SUMS":
                continue
            name = item.name.removeprefix(prefix)
            if (name not in INPUTS or not item.name.startswith(prefix) or name in copied
                    or not item.isfile() or not 0 < item.size <= LIMIT):
                raise ValueError("Unexpected USB input")
            path = target / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(archive.extractfile(item).read())
            copied.add(name)
    if copied != INPUTS:
        raise ValueError("Incomplete USB archive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--key", required=True, type=Path)
    parser.add_argument("--public-key", default=ROOT / "release/pilot-signing.pub", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--purpose", choices=("station", "rollback-test", "usb-diagnostic"), default="station")
    args = parser.parse_args()
    rollback_test = args.purpose == "rollback-test"
    manifest_file = {"station": "pilot.json", "rollback-test": "rollback-test.json",
                     "usb-diagnostic": "usb-diagnostic.json"}[args.purpose]
    manifest = json.loads((ROOT / "release" / manifest_file).read_text())
    version = manifest["version"]
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-rc\.[0-9]+)?", version):
        raise ValueError("Invalid release version")
    if args.purpose != "station" and "-rc." not in version:
        raise ValueError("Test images require an explicit candidate version")
    kind = "usb" if args.purpose == "station" else args.purpose
    filename = f"nearic-box-{version}-{kind}-unsigned.tar.gz"
    if manifest["archive"] != filename or not re.fullmatch("[a-f0-9]{40}", manifest["commit"]):
        raise ValueError("Invalid release source")
    url = f"https://raw.githubusercontent.com/Hireminds/nearic/{manifest['commit']}/{filename}"
    with urllib.request.urlopen(url, timeout=60) as response:
        data = response.read(LIMIT + 1)
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        build = work / "inputs"
        bundle = work / "signed"
        read_inputs(data, version, manifest["sha256"], build)
        image = (build / "nearic.bin").read_bytes()
        if not PILOT_PROFILE_MARKER.search(image):
            raise ValueError("The pinned firmware is missing an embedded pilot profile")
        if (ROLLBACK_MARKER in image) != rollback_test:
            raise ValueError("The pinned firmware does not match the selected purpose")
        dns_trace = b"send server=%s local_port=%u id=%u result=%d" in image
        if dns_trace != (args.purpose == "usb-diagnostic"):
            raise ValueError("USB DNS diagnostics must use a separate diagnostic release")
        subprocess.run([sys.executable, str(ROOT / "scripts/package-box-release.py"), "--build-dir", str(build),
                        "--signing-key", str(args.key), "--version", version, "--output", str(bundle)], check=True)
        subprocess.run([sys.executable, "-m", "espsecure", "verify_signature", "--version", "2",
                        "--keyfile", str(args.public_key), str(bundle / "nearic.bin")], check=True)
        args.output.mkdir()
        path = args.output / f"nearic-{version}-{kind}.zip"
        with zipfile.ZipFile(path, "x", zipfile.ZIP_DEFLATED) as archive:
            for name in OUTPUTS:
                archive.write(bundle / name, name)
        bundle_hash = hashlib.sha256(path.read_bytes()).hexdigest()
        (args.output / "SHA256SUMS").write_text(f"{bundle_hash}  {path.name}\n")
        if rollback_test:
            return
        app = json.loads((bundle / "ota.json").read_text())
        admission = {"model": "esp32-s3-box-3b", "version": version, "appSha256": app["sha256"],
                     "appSize": app["size"], "bundleSha256": bundle_hash, "bundleSize": path.stat().st_size}
        receipt = "usb-diagnostic.json" if args.purpose == "usb-diagnostic" else "station-release.json"
        (args.output / receipt).write_text(json.dumps(admission, indent=2) + "\n")


if __name__ == "__main__":
    main()
