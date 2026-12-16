#!/usr/bin/env python3
"""Reuse a successful ESP32-S3 build only for a subsequent pilot manifest pin."""

import hashlib
import io
import json
import os
from pathlib import Path
import re
import tarfile
import tempfile
import urllib.request
import zipfile

LIMIT = 12 * 1024 * 1024
INPUTS = {"nearic.bin", "flasher_args.json", "bootloader/bootloader.bin",
          "partition_table/partition-table.bin", "ota_data_initial.bin"}


def inputs(data, prefix=""):
    files = {}
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for item in archive:
            if item.isdir() or (prefix and item.name == "SHA256SUMS"):
                continue
            name = item.name.removeprefix(prefix)
            if (not item.isfile() or not item.name.startswith(prefix) or name not in INPUTS
                    or name in files or not 0 < item.size <= LIMIT):
                raise ValueError("Unexpected build input")
            files[name] = archive.extractfile(item).read()
    if files.keys() != INPUTS:
        raise ValueError("Incomplete firmware build")
    return files


def reuse(event, repo, get_json, download, manifest, build_dir, pilot_version):
    pr = event["pull_request"]
    head = pr["head"]
    before = event["before"]
    if (event["action"] != "synchronize" or head["repo"]["full_name"] != repo
            or not re.fullmatch("[0-9a-f]{40}", before)):
        raise ValueError("Not a same-repository update")
    change = get_json(f"commits/{head['sha']}")
    if ([p["sha"] for p in change["parents"]] != [before]
            or [(f["filename"], f["status"]) for f in change["files"]] != [("release/pilot.json", "modified")]):
        raise ValueError("The update is not a single manifest pin")

    # A PR artifact is named for its test merge, while runs are indexed by head.
    runs = get_json("actions/workflows/firmware-ci.yml/runs?"
                    f"head_sha={before}&event=pull_request&status=success")["workflow_runs"]
    run = next((r for r in runs if r["head_sha"] == before and r["head_branch"] == head["ref"]
                and r["head_repository"]["full_name"] == repo and r["event"] == "pull_request"
                and r["conclusion"] == "success"), None)
    if not run:
        raise ValueError("No successful build for the previous head")
    artifacts = get_json(f"actions/runs/{run['id']}/artifacts")["artifacts"]
    pattern = re.compile(r"nearic-box-unsigned-([a-f0-9]{40})-" + str(run["run_attempt"]))
    candidates = [a for a in artifacts if not a["expired"] and pattern.fullmatch(a["name"])]
    if len(candidates) != 1:
        raise ValueError("No unique build artifact")
    artifact = candidates[0]
    merge = pattern.fullmatch(artifact["name"]).group(1)
    parents = get_json(f"git/commits/{merge}")["parents"]
    if [p["sha"] for p in parents] != [pr["base"]["sha"], before]:
        raise ValueError("The previous build used a different base or head")

    version = manifest["version"]
    filename = f"nearic-box-{version}-usb-unsigned.tar.gz"
    if (not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-rc\.[0-9]+)?", version)
            or (pilot_version and version != pilot_version) or manifest["archive"] != filename
            or not re.fullmatch("[0-9a-f]{40}", manifest["commit"])):
        raise ValueError("Inconsistent pilot manifest")
    pinned = download(f"https://raw.githubusercontent.com/{repo}/{manifest['commit']}/{filename}")
    if hashlib.sha256(pinned).hexdigest() != manifest["sha256"]:
        raise ValueError("Unexpected manifest digest")
    data = download(f"actions/artifacts/{artifact['id']}/zip")
    if artifact["digest"] != "sha256:" + hashlib.sha256(data).hexdigest():
        raise ValueError("Unexpected artifact digest")
    with zipfile.ZipFile(io.BytesIO(data)) as bundle:
        if bundle.namelist() != ["nearic-box-unsigned.tar.gz"] or bundle.infolist()[0].file_size > LIMIT:
            raise ValueError("Unexpected artifact layout")
        built = inputs(bundle.read("nearic-box-unsigned.tar.gz"))
    descriptor = built["nearic.bin"][48:80]
    if (built != inputs(pinned, f"inputs/{version}/") or len(descriptor) != 32
            or not descriptor.startswith(version.encode() + b"\0")):
        raise ValueError("Pinned files or embedded version differ")

    # Expose the verified files together, leaving no partial output on fallback.
    with tempfile.TemporaryDirectory(dir=build_dir.parent) as tmp:
        stage = Path(tmp) / "build"
        for name, contents in built.items():
            path = stage / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(contents)
        stage.rename(build_dir)
    return run["id"]


def main():
    repo = os.environ["GITHUB_REPOSITORY"]

    def download(path):
        if path.startswith("https://raw.githubusercontent.com/"):
            request = urllib.request.Request(path)
        else:
            request = urllib.request.Request(f"https://api.github.com/repos/{repo}/{path}")
            # Artifact downloads redirect to a short-lived storage URL.
            request.add_unredirected_header("Authorization", "Bearer " + os.environ["GITHUB_TOKEN"])
        with urllib.request.urlopen(request, timeout=12) as response:
            data = response.read(LIMIT + 1)
        if len(data) > LIMIT:
            raise ValueError("Download too large")
        return data

    try:
        run_id = reuse(json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text()), repo,
                       lambda path: json.loads(download(path)), download,
                       json.loads(Path("release/pilot.json").read_text()), Path("firmware/build"),
                       os.environ.get("NEARIC_PILOT_VERSION"))
    except Exception as error:
        # This optimization must never prevent a normal build or log signed URLs.
        print(f"Building from source ({type(error).__name__})")
        return
    print(f"All five pilot files match Firmware CI run {run_id}")
    with open(os.environ["GITHUB_OUTPUT"], "a") as output:
        print("reused=true", file=output)


if __name__ == "__main__":
    main()
