import hashlib
import importlib.util
import io
import json
from pathlib import Path
import sqlite3
import tempfile
import unittest
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location(
    "station", ROOT / "scripts/nearic-station.py"
)
station = importlib.util.module_from_spec(spec)
spec.loader.exec_module(station)


class StationTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.work = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)
        self.operation = station.b64(bytes(range(16)))
        self.device = station.b64(bytes(range(16, 32)))

    def test_operation_survives_restart_and_is_bound_to_origin_and_board(self):
        path = self.work / "operations"
        with sqlite3.connect(path) as db:
            original = station.operation_for(db, "https://one.example", "123")
        db.close()
        with sqlite3.connect(path) as db:
            self.assertEqual(
                original, station.operation_for(db, "https://one.example", "123")
            )
            self.assertNotEqual(
                original, station.operation_for(db, "https://two.example", "123")
            )
            self.assertNotEqual(
                original, station.operation_for(db, "https://one.example", "456")
            )
        db.close()

    def test_bad_label_never_enters_print_queue(self):
        result = {
            "status": "ready",
            "operationId": self.operation,
            "deviceId": self.device,
            "label": {"serial": "N-1", "qrPayload": "other"},
        }
        with self.assertRaises(ValueError), patch("subprocess.run") as send:
            station.print_label(result, None)
        send.assert_not_called()
        with self.assertRaises(ValueError):
            station.check_reply(result, self.device)

    def test_pdf_can_be_recreated_offline_from_ready_reply(self):
        reply = {
            "status": "ready",
            "deviceId": self.device,
            "label": {"serial": "N-1", "qrPayload": self.device},
        }
        for name in ("original", "copy"):
            path = self.work / name
            station.print_label(reply, path)
            self.assertTrue(path.read_bytes().startswith(b"%PDF-"))

    def test_refuses_untrusted_reset_options_before_esptool(self):
        payload = io.BytesIO()
        digest = hashlib.sha256(b"app").hexdigest()
        meta = {"version": "1.0.0", "size": 3, "sha256": digest}
        with zipfile.ZipFile(payload, "w") as archive:
            for name in station.LAYOUT:
                contents = b"\xff" * 0x2000 if name == "ota-data.bin" else b"app"
                archive.writestr(name, contents)
            archive.writestr("flash_args", "--erase-all")
            archive.writestr("ota.json", json.dumps(meta))
        data = payload.getvalue()
        release = {
            "version": "1.0.0",
            "appSize": 3,
            "appSha256": digest,
            "bundle": {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()},
        }
        with (
            self.assertRaisesRegex(ValueError, "layout"),
            patch("subprocess.run") as flash,
        ):
            station.verify_bundle(data, release, self.work, "unused")
        flash.assert_not_called()
        with self.assertRaisesRegex(ValueError, "digest"):
            station.verify_bundle(data + b"changed", release, self.work, "unused")

    def test_origin_rejects_non_https_or_userinfo(self):
        for origin in [
            "http://example.org",
            "https://user:pass@example.org",
            "https://example.org/api",
        ]:
            with self.assertRaises(ValueError):
                station.Service(origin, "fixture")
