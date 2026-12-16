import hashlib
import io
from pathlib import Path
import runpy
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile


reuse = runpy.run_path(str(Path(__file__).resolve().parents[2] / "scripts/reuse_pilot_build.py"))["reuse"]
REPO = "Hireminds/nearic"
VERSION = "0.1.2-rc.99"
BASE, BEFORE, HEAD, MERGE, PIN = (c * 40 for c in "abcde")
FILES = {
    "nearic.bin": bytes(48) + VERSION.encode().ljust(32, b"\0") + b"https://pilot.example.test/box\0",
    "bootloader/bootloader.bin": b"boot",
    "partition_table/partition-table.bin": b"partition",
    "ota_data_initial.bin": b"ota",
    "flasher_args.json": b"{}",
}


def archive(files, prefix=""):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        for name, contents in files.items():
            item = tarfile.TarInfo(prefix + name)
            item.size = len(contents)
            tar.addfile(item, io.BytesIO(contents))
    return buf.getvalue()


class ReusePilotBuildTests(unittest.TestCase):
    def setUp(self):
        self.head = {"sha": HEAD, "ref": "pilot", "repo": {"full_name": REPO}}
        self.event = {"action": "synchronize", "before": BEFORE,
                      "pull_request": {"head": self.head, "base": {"sha": BASE}}}
        self.commit = {"parents": [{"sha": BEFORE}],
                       "files": [{"filename": "release/pilot.json", "status": "modified"}]}
        self.run_info = {"id": 42, "head_sha": BEFORE, "head_repository": {"full_name": REPO},
                         "head_branch": "pilot", "event": "pull_request",
                         "conclusion": "success", "run_attempt": 1}
        self.artifact = {"id": 123, "name": f"nearic-box-unsigned-{MERGE}-1", "expired": False}
        self.merge = {"parents": [{"sha": BASE}, {"sha": BEFORE}]}
        self.api = {
            f"commits/{HEAD}": self.commit,
            "actions/workflows/firmware-ci.yml/runs": {"workflow_runs": [self.run_info]},
            "actions/runs/42/artifacts": {"artifacts": [self.artifact]},
            f"git/commits/{MERGE}": self.merge,
        }

    def check_reuse(self, ci=FILES, pinned=FILES, version=VERSION, artifact_digest=None, **override):
        target = Path(self.enterContext(tempfile.TemporaryDirectory())) / "build"
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as z:
            z.writestr("nearic-box-unsigned.tar.gz", archive(ci))
        self.artifact["digest"] = artifact_digest or "sha256:" + hashlib.sha256(buf.getvalue()).hexdigest()
        raw = archive(pinned, f"inputs/{VERSION}/")
        name = f"nearic-box-{VERSION}-usb-unsigned.tar.gz"
        manifest = {"version": VERSION, "commit": PIN, "archive": name,
                    "sha256": hashlib.sha256(raw).hexdigest(), **override}
        downloads = {"actions/artifacts/123/zip": buf.getvalue(),
                     f"https://raw.githubusercontent.com/{REPO}/{PIN}/{name}": raw}

        def get_json(path):
            return self.api[path.split("?")[0]]

        try:
            run_id = reuse(self.event, REPO, get_json, downloads.__getitem__, manifest, target, version)
        except ValueError:
            self.assertFalse(target.exists(), "A failed reuse must leave a clean build directory")
            raise
        self.assertEqual(run_id, 42)
        for filename, payload in ci.items():
            self.assertEqual((target / filename).read_bytes(), payload)

    def test_restores_exact_previous_build_for_pin_only_commit(self):
        self.check_reuse()

    def test_rejects_changed_inputs_and_unrelated_runs(self):
        source = {"filename": "firmware/main/main.c", "status": "modified"}
        for obj, change in [
            (self.event, {"action": "opened"}),
            (self.head, {"repo": {"full_name": "other/nearic"}}),
            (self.commit, {"parents": [{"sha": BASE}]}),
            (self.commit, {"parents": [{"sha": BEFORE}, {"sha": BASE}]}),
            (self.commit, {"files": [source]}),
            (self.commit, {"files": self.commit["files"] + [source]}),
            (self.run_info, {"head_sha": HEAD}),
            (self.run_info, {"head_repository": {"full_name": "other/nearic"}}),
            (self.run_info, {"head_branch": "other"}),
            (self.run_info, {"event": "push"}),
            (self.run_info, {"conclusion": "failure"}),
            (self.artifact, {"expired": True}),
            (self.artifact, {"name": f"nearic-box-unsigned-{MERGE}-2"}),
            (self.api["actions/runs/42/artifacts"], {"artifacts": [self.artifact, self.artifact]}),
            (self.merge, {"parents": [{"sha": PIN}, {"sha": BEFORE}]}),
            (self.merge, {"parents": [{"sha": BASE}, {"sha": PIN}]}),
        ]:
            with self.subTest(change=change), patch.dict(obj, change), self.assertRaises(ValueError):
                self.check_reuse()

    def test_rejects_changed_files_even_with_matching_archive_digest(self):
        for name, data in FILES.items():
            with self.subTest(name=name), self.assertRaises(ValueError):
                self.check_reuse(pinned={**FILES, name: data + b"!"})

    def test_matching_archives_must_still_have_all_five_files(self):
        incomplete = FILES.copy()
        del incomplete["ota_data_initial.bin"]
        with self.assertRaises(ValueError):
            self.check_reuse(ci=incomplete, pinned=incomplete)

    def test_rejects_wrong_digest_or_version(self):
        with self.assertRaises(ValueError):
            self.check_reuse(artifact_digest="sha256:" + "0" * 64)
        with self.assertRaises(ValueError):
            self.check_reuse(sha256="0" * 64)
        with self.assertRaises(ValueError):
            self.check_reuse(version="0.1.2-rc.98")
        wrong = {**FILES, "nearic.bin": FILES["nearic.bin"].replace(b"rc.99", b"rc.98")}
        with self.assertRaises(ValueError):
            self.check_reuse(ci=wrong, pinned=wrong)
        truncated = {**FILES, "nearic.bin": bytes(48) + VERSION.encode()}
        with self.assertRaises(ValueError):
            self.check_reuse(ci=truncated, pinned=truncated)
