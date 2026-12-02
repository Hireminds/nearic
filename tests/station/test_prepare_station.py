import hashlib
import importlib.util
import io
import json
import sqlite3
import ssl
import tempfile
import unittest
import urllib.error
import zipfile
from pathlib import Path
from unittest.mock import Mock, patch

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

    def test_login_validates_token_once_and_prepare_reuses_saved_profile(self):
        origin = "https://pilot.example"
        token = station.b64(bytes(range(32)))
        secrets = {}
        session = {"operatorName": "Operator A"}
        with (
            patch.dict("os.environ", {"NEARIC_UNIFIED_CLI": "1"}, clear=True),
            patch("sys.stdin.isatty", return_value=True),
            patch("getpass.getpass", return_value=token) as prompt,
            patch("keyring.get_password", side_effect=lambda s, a: secrets.get((s, a))),
            patch(
                "keyring.set_password",
                side_effect=lambda s, a, v: secrets.update({(s, a): v}),
            ),
            patch.object(
                station.Service, "request", autospec=True, return_value=session
            ) as request,
            patch("sys.argv", ["nearic", "login", origin + "/"]),
        ):
            with patch("sys.stdout", new_callable=io.StringIO) as output:
                station.main()
            self.assertIn("nearic operator prepare", output.getvalue())
            service, path = request.call_args.args
            self.assertEqual(
                (service.origin, service.token, path),
                (origin, token, "/station/v2/session"),
            )
            with (
                patch(
                    "sys.argv",
                    ["nearic", "prepare"],
                ),
                patch("serial.tools.list_ports.comports", return_value=[
                    Mock(device="/dev/cu.Bluetooth-Incoming-Port", vid=None, pid=None),
                    Mock(device="/dev/cu.usbmodem101", vid=0x303A, pid=0x1001),
                ]),
                patch.object(Path, "home", return_value=self.work),
                patch.object(station, "prepare") as prepare,
                patch.object(station, "print_label"),
            ):
                station.main()
                service = prepare.call_args.args[0]
                self.assertEqual(prepare.call_args.args[1], "/dev/cu.usbmodem101")
                self.assertEqual((service.origin, service.token, service.api), (origin, token, station.PERSONAL_API))
            prompt.assert_called_once()

    def test_unified_and_legacy_entrypoints_show_the_matching_login_command(self):
        for mode, command in [("1", "nearic operator login"), ("0", "./nearic login")]:
            for origin in ("", "https://pilot.example"):
                with (
                    self.subTest(mode=mode, origin=origin),
                    patch.dict("os.environ", {"NEARIC_UNIFIED_CLI": mode, "NEARIC_STATION_ORIGIN": origin}),
                    patch("sys.argv", ["nearic", "prepare"]),
                    patch("keyring.get_password", return_value=None),
                    patch("sys.stderr", new_callable=io.StringIO) as stderr,
                    self.assertRaises(SystemExit),
                ):
                    station.main()
                self.assertIn(command, stderr.getvalue())
                self.assertNotIn("недоступно", stderr.getvalue())

    def test_first_unified_login_prompts_for_valid_origin_before_secret(self):
        for origin, valid in [("https://pilot.example", True), ("http://pilot.example", False)]:
            with (
                self.subTest(origin=origin),
                patch.dict("os.environ", {"NEARIC_UNIFIED_CLI": "1"}, clear=True),
                patch("sys.argv", ["nearic", "login"]),
                patch("sys.stdin.isatty", return_value=True),
                patch("keyring.get_password", return_value=None),
                patch("builtins.input", return_value=origin) as read_origin,
                patch("getpass.getpass", return_value=station.b64(bytes(range(32)))) as read_token,
                patch.object(station.Service, "request", return_value={"operatorName": "Operator"}) as request,
                patch("keyring.set_password") as save,
            ):
                if valid:
                    station.main()
                    read_token.assert_called_once()
                    request.assert_called_once_with("/station/v2/session")
                    save.assert_any_call("nearic-station-profile", "origin", origin)
                else:
                    with self.assertRaisesRegex(ValueError, "HTTPS origin"):
                        station.main()
                    read_token.assert_not_called()
                    save.assert_not_called()
                read_origin.assert_called_once()

    def test_origin_prompt_is_limited_to_interactive_first_unified_login(self):
        origin = "https://pilot.example"
        for mode, argv, stored, tty in [
            ("1", ["login", origin], None, True), ("1", ["login"], origin, True),
            ("1", ["login"], None, False), ("1", ["login", "--credential-stdin"], None, True),
            ("0", ["login"], None, True),
        ]:
            with (
                self.subTest(mode=mode, argv=argv, stored=stored, tty=tty),
                patch.dict("os.environ", {"NEARIC_UNIFIED_CLI": mode}, clear=True),
                patch("sys.argv", ["nearic", *argv]), patch("sys.stdin.isatty", return_value=tty),
                patch("sys.stderr", new_callable=io.StringIO),
                patch("keyring.get_password", return_value=stored),
                patch("builtins.input") as read_origin,
                patch("getpass.getpass", return_value=station.b64(bytes(range(32)))),
                patch.object(station.Service, "request", return_value={"operatorName": "Operator"}),
                patch("keyring.set_password"),
            ):
                if stored or origin in argv:
                    station.main()
                else:
                    with self.assertRaises(SystemExit):
                        station.main()
                read_origin.assert_not_called()

    def test_keyring_failure_on_read_or_write_names_the_platform_store(self):
        token = station.b64(bytes(range(32)))
        for platform, hint in [("darwin", "Связку ключей"), ("linux", "Secret Service")]:
            for operation in ["read", "write"]:
                args = ["prepare"] if operation == "read" else ["login", "https://pilot.example"]
                # Some backends propagate native exceptions with sensitive details.
                failure = RuntimeError(token)
                with (
                    self.subTest(platform=platform, operation=operation),
                    patch("sys.platform", platform),
                    patch("sys.argv", ["nearic", *args]),
                    patch.dict("os.environ", {}, clear=True),
                    patch("sys.stdin.isatty", return_value=True),
                    patch("getpass.getpass", return_value=token),
                    patch("keyring.get_password", side_effect=failure),
                    patch("keyring.set_password", side_effect=failure),
                    patch.object(station.Service, "request", return_value={"operatorName": "Operator"}),
                    self.assertRaises(SystemExit) as stopped,
                ):
                    station.main()
                self.assertIn(hint, str(stopped.exception))
                self.assertNotIn(token, str(stopped.exception))

    def test_login_never_saves_rejected_token(self):
        with (
            patch("sys.argv", ["nearic", "login", "https://pilot.example"]),
            patch("sys.stdin.isatty", return_value=True),
            patch("getpass.getpass", return_value=station.b64(bytes(range(32)))),
            patch.object(
                station.Service,
                "request",
                side_effect=urllib.error.HTTPError(
                    "https://pilot.example", 401, "Unauthorized", {}, None
                ),
            ),
            patch("keyring.set_password") as save,
            self.assertRaises(SystemExit),
        ):
            station.main()
        save.assert_not_called()

    def test_import_uses_service_credential_without_prompting_or_printing_token(self):
        token = station.b64(bytes(range(32)))
        credential = io.StringIO(
            json.dumps({"stationToken": token, "stationId": "pilot"})
        )
        with (
            patch.dict("os.environ", {"NEARIC_UNIFIED_CLI": "1"}),
            patch(
                "sys.argv",
                ["nearic", "login", "https://pilot.example", "--credential-stdin"],
            ),
            patch("sys.stdin", credential),
            patch("sys.stdout", new_callable=io.StringIO) as output,
            patch("getpass.getpass") as prompt,
            patch.object(
                station.Service,
                "request",
                side_effect=[
                    urllib.error.HTTPError("https://pilot.example", 401, "Unauthorized", {}, None),
                    {"stationCode": "pilot", "operatorName": "A"},
                ],
            ),
            patch("keyring.set_password") as save,
        ):
            station.main()
        save.assert_any_call("nearic-station", "https://pilot.example", token)
        prompt.assert_not_called()
        self.assertNotIn(token, output.getvalue())
        self.assertIn("nearic operator prepare", output.getvalue())
        self.assertNotIn("./nearic", output.getvalue())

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

    def test_retrying_a_lost_reservation_response_reuses_the_same_request(self):
        mac = "001122334455"
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        for api in (station.API, station.PERSONAL_API):
            service = Mock(origin="https://nearic.example", api=api)
            received = []

            def reservation(path, body):
                received.append((path, dict(body)))
                if len(received) == 1:
                    raise urllib.error.URLError(ssl.SSLEOFError("unexpected EOF"))
                return {**received[0][1], "deviceId": self.device, "status": "reserved"}

            service.request.side_effect = reservation
            with self.subTest(api=api), patch("time.sleep") as sleep:
                result = station.reserve(service, db, mac)
                self.assertEqual(received, [received[0], received[0]])
                self.assertEqual(result["operationId"], received[0][1]["operationId"])
                sleep.assert_called_once()

    def test_reservation_stops_after_repeated_disconnects_and_fails_fast_on_rejection(self):
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        for error, attempts in [
            (ConnectionResetError(), 3),
            (urllib.error.URLError(ssl.SSLCertVerificationError("invalid certificate")), 1),
            (urllib.error.HTTPError("https://nearic.example", 401, "Unauthorized", {}, None), 1),
        ]:
            service = Mock(origin="https://nearic.example", api=station.PERSONAL_API)
            service.request.side_effect = error
            with self.subTest(error=error), patch("time.sleep") as sleep, self.assertRaises(OSError) as caught:
                station.reserve(service, db, "001122334455")
            self.assertEqual(service.request.call_count, attempts)
            self.assertEqual(sleep.call_count, attempts - 1)
            if attempts == 1:
                self.assertIs(caught.exception, error)
            else:
                self.assertIn("резервировании", str(caught.exception))

    def test_second_operator_discovers_operation_on_another_computer(self):
        mac = "001122334455"
        hardware = {"kind": "esp32-base-mac", "value": mac}
        service = Mock(origin="https://nearic.example", api=station.PERSONAL_API)
        record = {}

        def reservation(path, body):
            self.assertEqual(path, station.PERSONAL_API)
            self.assertEqual(body["hardwareId"], hardware)
            if not record:
                record.update(operationId=body["operationId"], deviceId=self.device,
                              hardwareId=hardware, status="reserved")
            return dict(record)

        service.request.side_effect = reservation
        for computer in ("first", "second"):
            db = sqlite3.connect(self.work / computer)
            self.addCleanup(db.close)
            first = station.reserve(service, db, mac)
            proposed = service.request.call_args.args[1]["operationId"]
            if computer == "second":
                self.assertNotEqual(proposed, record["operationId"])
            self.assertEqual(first["operationId"], record["operationId"])
            self.assertEqual(station.reserve(service, db, mac), first)
            self.assertEqual(service.request.call_args.args[1]["operationId"], record["operationId"])

        service.request.side_effect = None
        for change in ({"operationId": self.device}, {"deviceId": self.operation},
                       {"hardwareId": {"kind": "esp32-base-mac", "value": "aabbccddeeff"}}):
            service.request.return_value = {**record, **change}
            with self.subTest(change=change), self.assertRaises(ValueError):
                station.reserve(service, db, mac)

    def test_personal_handoff_uses_canonical_ids_in_paths_and_usb_proof(self):
        board = bytes(range(6))
        chip = Mock(CHIP_NAME="ESP32-S3")
        chip.flash_id.return_value = 0x180000
        chip.read_mac.return_value = board
        operator = Mock(origin="https://nearic.example", api=station.PERSONAL_API)
        base = f"{station.PERSONAL_API}/{self.operation}"
        digest = hashlib.sha256(b"signed app").digest()
        ready = {"operationId": self.operation, "deviceId": self.device, "status": "ready",
                 "label": {"qrPayload": self.device, "serial": "NR-0000000001"}}
        operator.request.side_effect = [
            {"operationId": self.operation, "deviceId": self.device, "status": "reserved",
             "hardwareId": {"kind": "esp32-base-mac", "value": board.hex()},
             "release": {"version": "0.1.2", "appSha256": digest.hex(), "bundle": {"path": base + "/bundle"}}},
            b"signed fixture", {"challengeId": self.device, "challenge": station.b64(bytes(32))}, ready,
        ]
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        with (
            patch("esptool.detect_chip", return_value=chip),
            patch.object(station, "verify_bundle", return_value=[]),
            patch("esptool.main"),
            patch.object(station, "device_proof", return_value=("public", "proof")) as proof,
        ):
            self.assertEqual(station.prepare(operator, "usb", None, db), ready)
        paths = [c.args[0] for c in operator.request.call_args_list]
        self.assertEqual(paths, [station.PERSONAL_API, base + "/bundle", base + "/challenge", base + "/complete"])
        frame = proof.call_args.args[1].split()
        self.assertEqual(frame[1:5], [board.hex(), "0.1.2", self.device, self.operation])
        self.assertNotEqual(operator.request.call_args_list[0].args[1]["operationId"], self.operation)
        self.assertEqual(operator.request.call_args.args[1], {"challengeId": self.device, "publicKey": "public", "proof": "proof"})

    def test_ready_personal_reservation_prints_existing_label_without_writing(self):
        chip = Mock(CHIP_NAME="ESP32-S3")
        chip.flash_id.return_value = 0x180000
        chip.read_mac.return_value = bytes(range(6))
        service = Mock(origin="https://nearic.example", api=station.PERSONAL_API)
        label = {"operationId": self.operation, "deviceId": self.device,
                 "status": "ready", "label": {"serial": "NR-0000000001", "qrPayload": self.device}}
        service.request.side_effect = [
            {**label, "hardwareId": {"kind": "esp32-base-mac", "value": bytes(range(6)).hex()}}, label,
        ]
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        with patch("esptool.detect_chip", return_value=chip), patch("esptool.main") as flash:
            self.assertEqual(station.prepare(service, "usb", None, db), label)
            flash.assert_not_called()
        self.assertEqual(service.request.call_args.args[0], f"{station.PERSONAL_API}/{self.operation}/label")

    def test_reprint_accepts_a_dash_prefixed_operation_without_usb(self):
        output = self.work / "label.pdf"
        for prefix in ("-A", "-h", "--"):
            operation = prefix + "A" * 20
            reply = {"operationId": operation, "deviceId": self.device}
            for args in (
                [operation],
                [operation, "--pdf", str(output)],
                ["--pdf", str(output), operation],
                ["--", operation],
            ):
                with (
                    self.subTest(args=args),
                    patch("sys.argv", ["nearic", "--origin", "https://pilot.example", "label", *args]),
                    patch("keyring.get_password", return_value="test-token"),
                    patch.object(station.Service, "request", return_value=reply) as request,
                    patch.object(station, "print_label") as label,
                ):
                    station.main()
                    request.assert_called_once_with(f"{station.API}/{operation}/label")
                    label.assert_called_once_with(reply, output if "--pdf" in args else None)

    def test_config_prompt_follows_successful_flash_reset_before_network_challenge(self):
        chip = Mock(CHIP_NAME="ESP32-S3")
        chip.flash_id.return_value = 0x180000
        chip.read_mac.return_value = bytes(range(6))
        service = Mock(origin="https://station.example", api=station.API)
        path = f"{station.API}/{self.operation}"
        reservation = {
            "operationId": self.operation,
            "deviceId": self.device,
            "status": "reserved",
            "release": {"version": "0.1.2", "bundle": {"path": path + "/bundle"}},
        }
        for write_fails in (False, True):
            with self.subTest(write_fails=write_fails):
                output = io.StringIO()

                def flash(arguments, esp):
                    self.assertIs(esp, chip)
                    self.assertIn("Отпустите Config", output.getvalue())
                    self.assertNotIn("Нажмите", output.getvalue())
                    self.assertEqual(arguments[arguments.index("--after") + 1], "hard_reset")
                    if write_fails:
                        raise OSError("flash interrupted")

                def request(route, *args, **kwargs):
                    if route == station.API:
                        return reservation
                    if route == path + "/bundle":
                        return b"fixture"
                    self.assertEqual(route, path + "/challenge")
                    self.assertIn("Нажмите и удерживайте Config", output.getvalue())
                    raise TimeoutError("challenge delayed")

                service.request.side_effect = request
                with (
                    patch("sys.stdout", output),
                    patch("esptool.detect_chip", return_value=chip),
                    patch("esptool.main", side_effect=flash),
                    patch.object(station, "verify_bundle", return_value=[]),
                    patch.object(station, "operation_for", return_value=self.operation),
                    self.assertRaisesRegex(OSError, "flash interrupted" if write_fails else "challenge delayed"),
                ):
                    station.prepare(service, "test-port", self.work / "public.pem", None)
                if write_fails:
                    self.assertNotIn("Нажмите", output.getvalue())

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
