import hashlib
import importlib.util
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "pilot-release.py"
spec = importlib.util.spec_from_file_location("pilot_release", SCRIPT)
pilot_release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pilot_release)


def make_unsigned_archive(version: str, app_bytes: bytes) -> tuple[bytes, str]:
    buf = io.BytesIO()
    prefix = f"inputs/{version}/"
    files = {
        "nearic.bin": app_bytes,
        "bootloader/bootloader.bin": b"boot",
        "partition_table/partition-table.bin": b"part",
        "ota_data_initial.bin": b"\xff" * 0x2000,
        "flasher_args.json": b"{}",
    }
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for rel, payload in files.items():
            info = tarfile.TarInfo(prefix + rel)
            info.size = len(payload)
            tf.addfile(info, io.BytesIO(payload))
    raw = buf.getvalue()
    return raw, hashlib.sha256(raw).hexdigest()


class _FakeResponse:
    def __init__(self, payload: bytes):
        self._payload = payload

    def __enter__(self):
        return self

    def __exit__(self, *args):
        return False

    def read(self, _limit: int) -> bytes:
        return self._payload


class PilotReleaseProfileGuardTests(unittest.TestCase):
    def test_rejects_station_firmware_without_embedded_pilot_profile(self):
        version = "0.1.2-rc.99"
        archive_bytes, digest = make_unsigned_archive(version, b"ESP32S3-APP-WITHOUT-PROFILE\x00")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "release").mkdir()
            (root / "release" / "pilot.json").write_text(
                json.dumps(
                    {
                        "version": version,
                        "commit": "a" * 40,
                        "archive": f"nearic-box-{version}-usb-unsigned.tar.gz",
                        "sha256": digest,
                    }
                )
            )
            argv = [
                str(SCRIPT),
                "--key",
                str(root / "dummy.key"),
                "--public-key",
                str(root / "dummy.pub"),
                "--output",
                str(root / "out"),
            ]
            with (
                patch.object(pilot_release, "ROOT", root),
                patch.object(sys, "argv", argv),
                patch("urllib.request.urlopen", return_value=_FakeResponse(archive_bytes)),
            ):
                with self.assertRaisesRegex(ValueError, "missing an embedded pilot profile"):
                    pilot_release.main()

    def test_profile_marker_matches_valid_box_registration_url(self):
        self.assertIsNotNone(pilot_release.PILOT_PROFILE_MARKER.search(b"\x00https://pilot.example.test/box\x00"))
        self.assertIsNone(pilot_release.PILOT_PROFILE_MARKER.search(b"\x00http://pilot.example.test/box\x00"))
        self.assertIsNone(pilot_release.PILOT_PROFILE_MARKER.search(b"\x00https://pilot.example.test/\x00"))


if __name__ == "__main__":
    unittest.main()
