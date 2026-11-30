#!/usr/bin/env python3
"""Package one ESP32-S3-BOX-3B build for USB installation and signed OTA."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.rsa import RSAPrivateKey


# This package targets the partition layout in firmware/partitions.csv.
# Separate flash writes preserve NVS between these ranges.
FLASH_ROLES = (
    ("bootloader", 0, 0x8000, "bootloader.bin"),
    ("partition-table", 0x8000, 0x1000, "partition-table.bin"),
    ("otadata", 0xF000, 0x2000, "ota-data.bin"),
    ("app", 0x20000, 0x700000, "nearic.bin"),
)
VERSION = re.compile(r"(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)(?:-rc\.[1-9][0-9]*)?")


def image_version(app):
    result = subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "image_info",
                             "--version", "2", str(app)], capture_output=True, text=True, check=True)
    match = re.search(r"^\s*App version:\s*(\S+)\s*$", result.stdout, re.MULTILINE)
    return match.group(1) if match else None


def flash_layout(build):
    metadata = json.loads((build / "flasher_args.json").read_text())
    if metadata["extra_esptool_args"]["chip"] != "esp32s3":
        raise ValueError("Expected an ESP32-S3 build")
    settings = metadata["flash_settings"]
    if (settings["flash_size"] not in ("keep", "16MB") or
            not re.fullmatch(r"[a-z0-9]+", settings["flash_mode"]) or
            not re.fullmatch(r"[a-z0-9]+", settings["flash_freq"])):
        raise ValueError("Incompatible BOX flash settings")
    files = {}
    declared = {}
    for role, offset, capacity, name in FLASH_ROLES:
        item = metadata[role]
        if int(item["offset"], 0) != offset or item["encrypted"] != "false":
            raise ValueError(f"Unexpected BOX flash address or encryption for {role}")
        path = (build / item["file"]).resolve(strict=True)
        if (not path.is_relative_to(build) or path.suffix != ".bin" or
                not path.is_file() or not 0 < path.stat().st_size <= capacity):
            raise ValueError(f"Invalid BOX artifact for {role}")
        if role == "otadata" and path.read_bytes() != b"\xff" * capacity:
            raise ValueError("The USB bundle needs an empty OTA selector")
        files[name] = path
        declared[offset] = item["file"]
    if {int(offset, 0): path for offset, path in metadata["flash_files"].items()} != declared:
        raise ValueError("Unexpected files in BOX flash layout")
    args = [f"--{key} {settings[key]}" for key in ("flash_mode", "flash_size", "flash_freq")]
    args.extend(f"{offset:#x} {name}" for _, offset, _, name in FLASH_ROLES)
    return files, "\n".join(args) + "\n"


def package(build, signing_key, version, output):
    if not VERSION.fullmatch(version) or len(version) >= 32:
        raise ValueError("Expected an explicit firmware release version")
    if output.exists() or output.is_symlink():
        raise ValueError("The output directory already exists")
    files, flash_args = flash_layout(build)
    if signing_key in files.values():
        raise ValueError("The release key cannot be a flash artifact")
    unsigned = files.pop("nearic.bin")
    if image_version(unsigned) != version:
        raise ValueError("The application image version does not match the requested release")
    key = serialization.load_pem_private_key(signing_key.read_bytes(), password=None)
    if not isinstance(key, RSAPrivateKey) or key.key_size != 3072:
        raise ValueError("BOX releases require an RSA-3072 signing key")

    with tempfile.TemporaryDirectory(prefix="nearic-release-", dir=output.parent) as work:
        work = Path(work)
        bundle = work / "bundle"
        bundle.mkdir()
        public_key = work / "verify.pem"
        public_key.write_bytes(key.public_key().public_bytes(serialization.Encoding.PEM,
                                                            serialization.PublicFormat.SubjectPublicKeyInfo))
        signed = bundle / "nearic.bin"
        subprocess.run([sys.executable, "-m", "espsecure", "sign_data", "--version", "2",
                        "--keyfile", str(signing_key), "--output", str(signed), str(unsigned)], check=True)
        subprocess.run([sys.executable, "-m", "espsecure", "verify_signature", "--version", "2",
                        "--keyfile", str(public_key), str(signed)], check=True)
        size = signed.stat().st_size
        if not 0 < size <= FLASH_ROLES[-1][2]:
            raise ValueError("Signed application does not fit the BOX OTA slot")
        for name, path in files.items():
            shutil.copyfile(path, bundle / name)
        with signed.open("rb") as image:
            digest = sha256(image.read()).hexdigest()
        (bundle / "ota.json").write_text(json.dumps({"version": version, "size": size, "sha256": digest}, indent=2) + "\n")
        (bundle / "flash_args").write_text(flash_args)
        bundle.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("firmware/build"))
    parser.add_argument("--signing-key", required=True, type=Path)
    parser.add_argument("--version", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        package(args.build_dir.resolve(strict=True), args.signing_key.resolve(strict=True),
                args.version, args.output.absolute())
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Could not package the BOX release: {error}\n")


if __name__ == "__main__":
    main()
