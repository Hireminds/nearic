"""Import a built @nearic/ui-box archive or verify the pinned firmware sources."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import tarfile

DEST = Path(__file__).resolve().parents[1] / "firmware/main/ui_box"
LOCK = DEST / "source.json"
FILES = ("volume.c", "volume.h", "box_tokens.h")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def read_package(archive):
    with tarfile.open(archive, "r:gz") as package:
        def read(name):
            member = package.getmember("package/" + name)
            if not member.isfile():
                raise ValueError(f"Expected a regular file: {name}")
            return package.extractfile(member).read()

        metadata = json.loads(read("package.json"))
        if metadata["name"] != "@nearic/ui-box":
            raise ValueError("Expected @nearic/ui-box")
        files = {name: read("dist/native/" + name) for name in FILES}
        lock = {
            "package": metadata["name"],
            "version": metadata["version"],
            "archiveSha256": sha256(archive.read_bytes()),
            "previewSha256": sha256(read("dist/volume.mjs")),
            "files": {name: sha256(data) for name, data in files.items()},
        }
        return lock, files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="?", type=Path)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--preview", type=Path, help="Pair the verified package with a firmware build")
    parser.add_argument("--revision", help="Full firmware source revision")
    args = parser.parse_args()
    if args.preview and (not args.archive or not re.fullmatch(r"[0-9a-f]{40}", args.revision or "")):
        parser.error("--preview requires an archive and --revision")
    if args.check or args.preview:
        lock = json.loads(LOCK.read_text())
        actual = {name: sha256((DEST / name).read_bytes()) for name in FILES}
        if actual != lock["files"]:
            parser.error("BOX sources differ from the pinned package")
        if args.archive and read_package(args.archive)[0] != lock:
            parser.error("Archive differs from the pinned package")
        if args.preview:
            settings = (DEST.parent / "volume_settings.h").read_text()
            step = re.search(r"^#define NEARIC_VOLUME_STEP (\d+)$", settings, re.MULTILINE)
            if not step or not 1 <= int(step[1]) <= 100:
                parser.error("Expected an integer volume step from 1 to 100")
            image = DEST.parents[1] / "build/nearic.bin"
            manifest = {
                "firmwareRevision": args.revision,
                "firmwareSha256": sha256(image.read_bytes()),
                "volumeStep": int(step[1]),
                "library": lock,
            }
            args.preview.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(image, args.preview / image.name)
            shutil.copyfile(args.archive, args.preview / args.archive.name)
            (args.preview / "box-preview.json").write_text(json.dumps(manifest, indent=2) + "\n")
        return
    if not args.archive:
        parser.error("Supply an archive to import or use --check")
    lock, files = read_package(args.archive)
    DEST.mkdir(exist_ok=True)
    for name, data in files.items():
        (DEST / name).write_bytes(data)
    LOCK.write_text(json.dumps(lock, indent=2) + "\n")


if __name__ == "__main__":
    main()
