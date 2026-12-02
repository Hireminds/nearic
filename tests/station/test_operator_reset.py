import contextlib
import importlib.util
import io
import sqlite3
import unittest
import urllib.error
import uuid
from pathlib import Path
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location("reset_station", Path(__file__).resolve().parents[2] / "scripts/nearic-station.py")
station = importlib.util.module_from_spec(spec)
spec.loader.exec_module(station)


class OperatorResetTests(unittest.TestCase):
    def setUp(self):
        self.board = bytes(range(6))
        self.mac = self.board.hex()
        self.request_id = "b8c4a3bb-4c26-40a5-a125-d4ed8653468a"
        self.path = f"{station.RESET_API}/{self.request_id}"
        self.hardware = {"kind": "esp32-base-mac", "value": self.mac}
        self.common = {
            "operationId": station.b64(b"o" * 16), "deviceId": station.b64(b"d" * 16),
            "serial": "NR-00001234", "hardwareId": self.hardware,
            "release": {"version": "0.1.2-rc.4", "appSha256": "ab" * 32,
                        "bundle": {"sha256": "cd" * 32, "path": self.path + "/bundle"}},
        }
        self.preview = {**self.common, "status": "available"}
        self.pending = {**self.common, "requestId": self.request_id, "status": "pending",
                        "proofOperationId": station.b64(b"r" * 16)}
        self.flashed = {**self.pending, "status": "flashed"}
        self.ready = {**self.flashed, "status": "ready",
                      "label": {"serial": self.common["serial"], "qrPayload": self.common["deviceId"]}}
        self.db = sqlite3.connect(":memory:")
        self.addCleanup(self.db.close)
        self.service = Mock(api=station.PERSONAL_API, origin="https://nearic.example")
        self.chip = Mock(secure_download_mode=False)
        self.chip.get_flash_encryption_enabled.return_value = False
        self.chip.get_secure_boot_enabled.return_value = False
        self.chip.read_mac.return_value = self.board
        self.rom = self.mock(station, "station_bootloader",
                             side_effect=lambda port, target: contextlib.nullcontext((self.chip, self.mac)))
        self.mock(station.uuid, "uuid4", return_value=uuid.UUID(self.request_id))
        self.mock(station.sys.stdin, "isatty", return_value=True)
        self.confirm = self.enterContext(patch("builtins.input", return_value=self.common["serial"]))
        self.verify = self.mock(station, "verify_bundle", return_value=(["signed-files"], True))
        self.run = self.enterContext(patch("esptool.main"))
        self.image = self.mock(station, "running_image_matches", return_value=True)
        self.usb = self.mock(station, "device_proof", return_value=("new-public", "proof"))
        self.challenge = {"challengeId": station.b64(b"c" * 16), "challenge": station.b64(b"n" * 32)}

    def mock(self, target, name, **kwargs):
        return self.enterContext(patch.object(target, name, **kwargs))

    def reset(self):
        station.reset(self.service, "usb", None, self.db)

    def paths(self):
        return [c.args[0] for c in self.service.request.call_args_list]

    def test_fresh_erases_even_with_same_image_then_verifies_new_proof(self):
        self.service.request.side_effect = [
            {}, self.preview, self.pending, b"archive", self.pending, self.flashed, self.challenge, self.ready,
        ]
        self.reset()
        self.assertEqual(self.paths(), ["/station/v2/session", station.RESET_API + "/preview", station.RESET_API,
                                        self.path + "/bundle", self.path, self.path + "/flashed",
                                        self.path + "/challenge", self.path + "/complete"])
        self.assertEqual(self.service.request.call_args_list[2].args[1]["expectedBundleSha256"], "cd" * 32)
        self.assertIn("--erase-all", self.run.call_args.args[0])
        self.assertIs(self.run.call_args.kwargs["esp"], self.chip)
        frame = self.usb.call_args.args[1].split()
        self.assertEqual(frame[1:5], [self.mac, "0.1.2-rc.4", self.common["deviceId"], self.pending["proofOperationId"]])
        self.assertEqual(self.db.execute("SELECT count(*) FROM reset_request").fetchone()[0], 0)

    def test_wrong_serial_and_noninteractive_do_not_begin_or_write(self):
        self.confirm.return_value = ""
        for interactive in (True, False):
            with self.subTest(interactive=interactive), patch.object(station.sys.stdin, "isatty", return_value=interactive):
                self.service.request.reset_mock()
                self.service.request.side_effect = [{}, self.preview]
                with self.assertRaises(ValueError):
                    self.reset()
                self.assertEqual(self.paths(), ["/station/v2/session", station.RESET_API + "/preview"])
                self.run.assert_not_called()

    def test_revoked_or_legacy_credential_cannot_reset(self):
        self.service.request.side_effect = urllib.error.HTTPError("url", 401, "Unauthorized", None, None)
        with self.assertRaises(urllib.error.HTTPError):
            self.reset()
        self.service.api = station.API
        with self.assertRaisesRegex(ValueError, "персональный"):
            self.reset()
        self.rom.assert_not_called()
        self.run.assert_not_called()

    def test_blank_board_reserves_a_serial_only_for_the_explicit_unknown_error(self):
        not_found = urllib.error.HTTPError("url", 404, "missing", {}, io.BytesIO(b'{"error":"preparation_not_found"}'))
        self.service.request.side_effect = [{}, not_found, self.preview]
        self.confirm.return_value = ""
        with patch.object(station, "reserve", return_value=self.common) as reserve:
            with self.assertRaisesRegex(ValueError, "отмен"):
                self.reset()
            reserve.assert_called_once_with(self.service, self.db, self.mac)
        self.assertNotIn(station.RESET_API, self.paths())
        self.run.assert_not_called()

    def test_unresolved_inventory_and_protected_flash_stop_before_begin(self):
        conflict = urllib.error.HTTPError("url", 409, "conflict", {}, io.BytesIO(b'{"error":"legacy_unresolved"}'))
        self.service.request.side_effect = [{}, conflict]
        with patch.object(station, "reserve") as reserve, self.assertRaisesRegex(ValueError, "этикетке"):
            self.reset()
        reserve.assert_not_called()
        self.service.request.reset_mock()
        self.service.request.side_effect = [{}]
        self.chip.get_flash_encryption_enabled.return_value = True
        with self.assertRaisesRegex(ValueError, "Защита flash"):
            self.reset()
        self.assertEqual(self.paths(), ["/station/v2/session"])
        self.run.assert_not_called()

    def test_invalid_bundle_cannot_erase_or_advance(self):
        self.service.request.side_effect = [{}, self.preview, self.pending, b"bad"]
        self.verify.side_effect = ValueError("Invalid signature")
        with self.assertRaisesRegex(ValueError, "signature"):
            self.reset()
        self.run.assert_not_called()
        self.assertNotIn(self.path + "/flashed", self.paths())

    def test_swapped_board_or_reset_response_aborts_before_erase(self):
        self.service.request.side_effect = [{}, self.preview, self.pending, b"archive", self.pending]
        self.chip.read_mac.side_effect = [self.board, bytes(reversed(self.board))]
        with self.assertRaisesRegex(ValueError, "колонка"):
            self.reset()
        self.run.assert_not_called()
        self.service.request.side_effect = [{}, {**self.pending, "hardwareId": {**self.hardware, "value": "ffffffffffff"}}]
        with self.assertRaisesRegex(ValueError, "колонку"):
            self.reset()
        self.run.assert_not_called()

    def test_lost_completion_on_previous_pc_resumes_without_second_erase(self):
        self.service.request.side_effect = [{}, self.flashed, b"archive", self.flashed, self.challenge,
                                            OSError("offline")]
        with self.assertRaises(OSError):
            self.reset()
        self.service.request.reset_mock()
        self.service.request.side_effect = [{}, self.preview, self.ready]
        self.reset()
        self.assertEqual(self.paths(), ["/station/v2/session", station.RESET_API + "/preview", self.path])
        self.confirm.assert_not_called()
        self.run.assert_not_called()

    def test_missing_flash_ack_uses_the_local_receipt_only_after_verifying_the_image(self):
        self.service.request.side_effect = [{}, self.pending, b"archive", self.pending, OSError("offline")]
        with self.assertRaises(OSError):
            self.reset()
        self.assertEqual(self.run.call_count, 1)
        self.service.request.side_effect = [{}, self.pending, b"archive", self.pending, self.flashed,
                                            self.challenge, self.ready]
        with patch.object(station, "flash_matches", return_value=True) as matches:
            self.reset()
        matches.assert_called_once()
        self.assertEqual(self.run.call_count, 1)

    def test_wrong_application_and_failed_write_never_complete(self):
        self.service.request.side_effect = [{}, self.pending, b"archive", self.pending]
        self.run.side_effect = OSError("USB disconnected")
        with self.assertRaises(OSError):
            self.reset()
        self.assertNotIn(self.path + "/flashed", self.paths())
        self.service.request.side_effect = [{}, self.flashed, b"archive", self.flashed, self.challenge]
        self.image.return_value = False
        with self.assertRaisesRegex(ValueError, "не подтвердила"):
            self.reset()
        self.usb.assert_not_called()
