import argparse
import base64
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
from pathlib import Path
import sys
import unittest
from unittest.mock import MagicMock, Mock, patch


SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "prepare-box.py"
spec = importlib.util.spec_from_file_location("prepare_box", SCRIPT)
prepare_box = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare_box)


def encode(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


class PreparationArgumentsTests(unittest.TestCase):
    def test_hyphen_prefixed_values_match_the_equals_form(self):
        device = encode(b"\xf8" + bytes(15))
        operation = encode(b"\xfb\xe0" + bytes(14))
        fingerprint = encode(b"\xf8" + bytes(31))
        self.assertTrue(device.startswith("-"))
        self.assertTrue(operation.startswith("--"))
        self.assertTrue(fingerprint.startswith("-"))
        fields = (("--device-id", device), ("--operation-id", operation),
                  ("--previous-key-sha256", fingerprint))
        for equals_form in (False, True):
            with self.subTest(equals_form=equals_form):
                arguments = [str(SCRIPT), "--port", "test-serial", "--timeout", "1"]
                for name, value in fields:
                    arguments.extend([f"{name}={value}"] if equals_form else [name, value])
                port = Mock()
                serial = MagicMock()
                serial.Serial.return_value.__enter__.return_value = port
                with (
                    patch.object(sys, "argv", arguments),
                    patch.dict(sys.modules, serial=serial),
                    patch.object(prepare_box, "exchange", return_value={}) as exchange,
                    redirect_stdout(io.StringIO()),
                    redirect_stderr(io.StringIO()),
                ):
                    prepare_box.main()
                exchange.assert_called_once_with(port, device, operation, fingerprint, 1)

    def test_next_flag_is_not_consumed_as_identifier(self):
        arguments = [str(SCRIPT), "--port", "test-serial", "--device-id", "--timeout", "1"]
        with patch.object(sys, "argv", arguments), redirect_stderr(io.StringIO()) as error:
            with self.assertRaises(SystemExit) as exc:
                prepare_box.main()
        self.assertEqual(exc.exception.code, 2)
        self.assertIn("argument --device-id: expected one argument", error.getvalue())

    def test_noncanonical_identifier_is_rejected(self):
        with self.assertRaises(argparse.ArgumentTypeError):
            prepare_box.canonical_field("-" + "A" * 20 + "B", 16)
