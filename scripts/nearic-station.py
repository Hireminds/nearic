#!/usr/bin/env python3
"""Prepare a Nearic over USB, or reprint a completed operation's label."""

import argparse
import base64
import contextlib
import fcntl
import getpass
import hashlib
import io
import json
import os
import re
import secrets
import sqlite3
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

MODEL = "esp32-s3-box-3b"
API = "/station/v1/preparations"
PERSONAL_API = "/station/v2/preparations"
LAYOUT = {
    "bootloader.bin": (0, 0x8000),
    "partition-table.bin": (0x8000, 0x1000),
    "ota-data.bin": (0xF000, 0x2000),
    "nearic.bin": (0x20000, 0x700000),
}
LIMIT = 12 * 1024 * 1024


def b64(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


def binary(value, size):
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9_-]+", value):
        raise ValueError("Invalid identifier in station protocol")
    data = base64.b64decode(
        value + "=" * (-len(value) % 4), altchars=b"-_", validate=True
    )
    if len(data) != size or b64(data) != value:
        raise ValueError("Invalid identifier size or encoding")
    return data


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def service_origin(origin):
    uri = urllib.parse.urlsplit(origin)
    if (
        uri.scheme != "https"
        or not uri.hostname
        or uri.username is not None
        or uri.password is not None
        or uri.path not in ("", "/")
        or uri.query
        or uri.fragment
    ):
        raise ValueError("Expected HTTPS origin")
    return origin.rstrip("/")


class Service:
    def __init__(self, origin, token, *, api=API):
        self.api = api
        self.origin = service_origin(origin)
        self.token = token
        self.http = urllib.request.build_opener(NoRedirect())

    def request(self, path, body=None, *, archive=False):
        request = urllib.request.Request(
            self.origin + path,
            data=None if body is None else json.dumps(body).encode(),
            headers={
                "Authorization": "Bearer " + self.token,
                "Content-Type": "application/json",
            },
        )
        limit = LIMIT if archive else 8192
        with self.http.open(request, timeout=45) as response:
            data = response.read(limit + 1)
        if len(data) > limit:
            raise ValueError("Service response exceeded size limit")
        return data if archive else json.loads(data)


def operation_for(db, origin, mac):
    with db:
        db.execute(
            "CREATE TABLE IF NOT EXISTS preparation(origin TEXT, mac TEXT, operation TEXT, PRIMARY KEY(origin, mac))"
        )
        db.execute(
            "INSERT OR IGNORE INTO preparation VALUES(?,?,?)",
            (origin, mac, b64(secrets.token_bytes(16))),
        )
        return db.execute(
            "SELECT operation FROM preparation WHERE origin=? AND mac=?", (origin, mac)
        ).fetchone()[0]



def request_reservation(service, body):
    # The same operation ID can be submitted again if the service's reply was lost.
    for attempt in range(1, 4):
        try:
            return service.request(service.api, body)
        except OSError as exc:
            cause = exc.reason if isinstance(exc, urllib.error.URLError) else exc
            tls_eof = isinstance(cause, ssl.SSLError) and (
                getattr(cause, "reason", None) == "UNEXPECTED_EOF_WHILE_READING"
            )
            if not isinstance(cause, (ssl.SSLEOFError, ConnectionResetError)) and not tls_eof:
                raise
            if attempt == 3:
                raise OSError(
                    "При резервировании колонки связь с сервисом трижды прервалась. "
                    "Запись прошивки ещё не началась. Повторите ту же команду."
                ) from exc
            print(f"Связь с сервисом прервалась. Повтор резервирования ({attempt + 1}/3)…",
                  file=sys.stderr, flush=True)
            time.sleep(attempt)


def reserve(service, db, mac):
    suggested = operation_for(db, service.origin, mac)
    body = {"operationId": suggested, "model": MODEL}
    if service.api == API:
        reply = request_reservation(service, body)
        check_reply(reply, suggested)
        return reply

    hardware = {"kind": "esp32-base-mac", "value": mac}
    # Keep legacy journal entries intact. A new PC can discover the same reservation.
    with db:
        db.execute(
            "CREATE TABLE IF NOT EXISTS personal_preparation("
            "origin TEXT, mac TEXT, operation TEXT, device TEXT, "
            "PRIMARY KEY(origin, mac), UNIQUE(origin, operation), UNIQUE(origin, device))"
        )
    previous = db.execute(
        "SELECT operation, device FROM personal_preparation WHERE origin=? AND mac=?",
        (service.origin, mac),
    ).fetchone()
    if previous:
        body["operationId"] = previous[0]
    reply = request_reservation(service, {**body, "hardwareId": hardware})
    if reply.get("hardwareId") != hardware or reply.get("status") not in ("reserved", "ready"):
        raise ValueError("Reservation does not match the connected board")
    operation = reply["operationId"]
    binary(operation, 16)
    device = check_reply(reply, previous[0] if previous else operation, previous[1] if previous else None)
    if previous is None:
        with db:
            db.execute(
                "INSERT INTO personal_preparation(origin, mac, operation, device) VALUES(?,?,?,?)",
                (service.origin, mac, operation, device),
            )
    return reply


def check_reply(reply, operation, device=None):
    if reply["operationId"] != operation or (device and reply["deviceId"] != device):
        raise ValueError(
            "Preparation response belongs to a different operation or device"
        )
    binary(reply["deviceId"], 16)
    return reply["deviceId"]


def verify_bundle(data, release, work, public_key):
    bundle = release["bundle"]
    if (
        len(data) != bundle["size"]
        or hashlib.sha256(data).hexdigest() != bundle["sha256"]
    ):
        raise ValueError("USB bundle digest mismatch")
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        files = archive.infolist()
        expected = set(LAYOUT) | {"flash_args", "ota.json"}
        if len(files) != len(expected) or {f.filename for f in files} != expected:
            raise ValueError("Unexpected USB archive layout")
        for entry in files:
            capacity = LAYOUT.get(entry.filename, (0, 4096))[1]
            if not 0 < entry.file_size <= capacity:
                raise ValueError("Unexpected USB image size")
            (work / entry.filename).write_bytes(archive.read(entry))
    app = (work / "nearic.bin").read_bytes()
    digest = hashlib.sha256(app).hexdigest()
    expected_meta = {"sha256": digest, "size": len(app), "version": release["version"]}
    if (
        json.loads((work / "ota.json").read_text()) != expected_meta
        or digest != release["appSha256"]
        or len(app) != release["appSize"]
        or (work / "ota-data.bin").read_bytes() != b"\xff" * 0x2000
    ):
        raise ValueError("Inconsistent USB release metadata")
    # Never pass archive-provided command-line arguments to esptool.
    args = (work / "flash_args").read_text().split()
    addresses = [
        field for name, (addr, _) in LAYOUT.items() for field in (hex(addr), name)
    ]
    if (
        len(args) != 14
        or args[:2] != ["--flash_mode", "dio"]
        or args[2] != "--flash_size"
        or args[3] not in ["keep", "16MB"]
        or args[4:6] != ["--flash_freq", "80m"]
        or args[6:] != addresses
    ):
        raise ValueError("Unsupported flash layout")
    subprocess.run(
        [
            sys.executable,
            "-m",
            "espsecure",
            "verify_signature",
            "--version",
            "2",
            "--keyfile",
            str(public_key),
            str(work / "nearic.bin"),
        ],
        check=True,
    )
    return args[:6] + [
        field
        for name, (addr, _) in LAYOUT.items()
        for field in (hex(addr), str(work / name))
    ]


def device_proof(port_name, frame, prefix, timeout=70):
    import serial

    deadline = time.monotonic() + timeout
    with serial.Serial(baudrate=115200, timeout=0.4, write_timeout=2) as port:
        port.port = port_name
        port.dtr = False
        port.rts = False
        while time.monotonic() < deadline:
            try:
                port.open()
            except serial.SerialException:
                time.sleep(0.4)
                continue
            break
        if not port.is_open:
            raise ValueError("USB port did not return after flashing")
        next_send = 0
        while time.monotonic() < deadline:
            if time.monotonic() >= next_send:
                port.write(frame.encode("ascii") + b"\n")
                next_send = time.monotonic() + 1
            words = port.read_until(size=400).decode("ascii", errors="replace").split()
            if words[:1] == ["NEARIC_PREPARE_ERROR_V1"]:
                raise ValueError(
                    "Device refused the preparation. Check board, firmware version and previous identity."
                )
            if words[: len(prefix)] == prefix and len(words) == len(prefix) + 2:
                public, proof = words[-2:]
                binary(public, 91)
                if not re.fullmatch(r"[A-Za-z0-9_-]{12,96}", proof):
                    raise ValueError("Malformed USB proof")
                return public, proof
    raise ValueError(
        "No station reply. Check Config on restart, USB port and firmware support; repeat prepare."
    )


def station_port(port):
    if port:
        return port
    from serial.tools.list_ports import comports

    ports = [
        item.device for item in comports() if (item.vid, item.pid) == (0x303A, 0x1001)
    ]
    if len(ports) != 1:
        raise ValueError(
            "Specify --port when exactly one Nearic USB port cannot be selected"
        )
    return ports[0]


def prepare(service, port, public_key, db):
    import esptool

    chip = esptool.detect_chip(port)
    try:
        if chip.CHIP_NAME != "ESP32-S3":
            raise ValueError("Expected ESP32-S3")
        chip.flash_spi_attach(0)
        if (chip.flash_id() >> 16) != 0x18:
            raise ValueError("Expected supported ESP32-S3 board with 16 MB flash")
        mac = bytes(chip.read_mac()).hex()
        reply = reserve(service, db, mac)
        operation, device = reply["operationId"], reply["deviceId"]
        path = f"{service.api}/{operation}"
        print("Operation", operation, flush=True)
        if reply["status"] == "ready":
            chip.hard_reset()
            label = service.request(path + "/label")
            check_reply(label, operation, device)
            return label
        if reply["status"] != "reserved":
            raise ValueError("Unknown preparation state")
        release = reply["release"]
        version = release["version"]
        if (
            not re.fullmatch(r"\d+\.\d+\.\d+(?:-rc\.\d+)?", version)
            or len(version) > 31
            or release["bundle"]["path"] != path + "/bundle"
        ):
            raise ValueError("Invalid release or bundle location")
        with tempfile.TemporaryDirectory() as temp:
            args = verify_bundle(
                service.request(path + "/bundle", archive=True),
                release,
                Path(temp),
                public_key,
            )
            print("Отпустите Config. Дождитесь подсказки после перезапуска.", flush=True)
            esptool.main(
                ["--chip", "esp32s3", "--after", "hard_reset", "write_flash", *args],
                esp=chip,
            )
    finally:
        chip._port.close()
    print("Нажмите и удерживайте Config до появления экрана подготовки по USB.", flush=True)
    challenge = service.request(path + "/challenge", {})
    binary(challenge["challengeId"], 16)
    binary(challenge["challenge"], 32)
    prefix = ["NEARIC_STATION_OK_V1", mac, version, device, operation]
    frame = " ".join(
        [
            "NEARIC_STATION_V1",
            *prefix[1:],
            challenge["challengeId"],
            challenge["challenge"],
            b64(bytes.fromhex(release["appSha256"])),
        ]
    )
    public, proof = device_proof(port, frame, prefix)
    label = service.request(
        path + "/complete",
        {"challengeId": challenge["challengeId"], "publicKey": public, "proof": proof},
    )
    check_reply(label, operation, device)
    return label


def print_label(reply, output):
    from reportlab.graphics import renderPDF
    from reportlab.graphics.barcode.qr import QrCodeWidget
    from reportlab.graphics.shapes import Drawing
    from reportlab.lib.units import mm
    from reportlab.pdfgen.canvas import Canvas

    device, label = reply["deviceId"], reply["label"]
    if (
        reply["status"] != "ready"
        or label["qrPayload"] != device
        or not re.fullmatch(r"[A-Za-z0-9-]{1,32}", label["serial"])
    ):
        raise ValueError("Invalid label response")
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "label.pdf"
        pdf = Canvas(str(path), pagesize=(62 * mm, 29 * mm))
        qr = QrCodeWidget(device, barWidth=27 * mm, barHeight=27 * mm, barBorder=4)
        drawing = Drawing(27 * mm, 27 * mm)
        drawing.add(qr)
        renderPDF.draw(drawing, pdf, 1 * mm, 1 * mm)
        pdf.setFont("Helvetica", 10)
        pdf.drawString(29 * mm, 18 * mm, "Nearic")
        width = pdf.stringWidth(label["serial"], "Helvetica-Bold", 16)
        pdf.setFont("Helvetica-Bold", min(16, 16 * 31 * mm / width))
        pdf.drawString(29 * mm, 9 * mm, label["serial"])
        pdf.save()
        if output:
            Path(output).write_bytes(path.read_bytes())
        else:
            subprocess.run(["lp", str(path)], check=True)
    print("Serial", label["serial"], "deviceId", device)


class StationCommandParser(argparse.ArgumentParser):
    def _parse_optional(self, arg_string):
        # A canonical 16-byte operation ID can start with '-', '-h' or '--'.
        if self.prog == "nearic label" and re.fullmatch(r"-[A-Za-z0-9_-]{20}[AQgw]", arg_string):
            return None
        return super()._parse_optional(arg_string)


@contextlib.contextmanager
def keyring_access():
    try:
        yield
    except Exception:
        # Keyring plugins can also raise native D-Bus or Keychain errors.
        # Backend messages may contain sensitive call arguments.
        if sys.platform == "darwin":
            hint = "Разблокируйте Связку ключей и разрешите доступ утилите."
        else:
            hint = "Откройте пользовательскую сессию с D-Bus и разблокируйте хранилище Secret Service."
        raise SystemExit(f"Системное хранилище учётных данных недоступно. {hint}") from None


def main():
    unified = os.environ.get("NEARIC_UNIFIED_CLI") == "1"
    login_command = "nearic operator login" if unified else "./nearic login"
    prepare_command = "nearic operator prepare" if unified else "./nearic prepare"
    parser = argparse.ArgumentParser(prog="nearic", description=__doc__)
    parser.add_argument(
        "--origin",
        default=os.environ.get("NEARIC_STATION_ORIGIN"),
        help="Nearic station service HTTPS origin",
    )
    commands = parser.add_subparsers(dest="command", required=True, parser_class=StationCommandParser)
    login = commands.add_parser("login", help="Save your Nearic station credentials")
    if unified:
        login.prog = login_command
    login.add_argument("service_origin", nargs="?", help="Nearic service HTTPS origin")
    login.add_argument(
        "--credential-stdin",
        action="store_true",
        help="Read the station credential issued by Nearic from a pipe",
    )
    prepare_cmd = commands.add_parser("prepare")
    if unified:
        prepare_cmd.prog = prepare_command
    prepare_cmd.add_argument("--port", help="Override automatic selection of a single connected BOX")
    prepare_cmd.add_argument(
        "--public-key",
        default=Path(__file__).resolve().parents[1] / "release/pilot-signing.pub",
        type=Path,
    )
    label_cmd = commands.add_parser("label")
    label_cmd.add_argument("operation")
    for cmd in (prepare_cmd, label_cmd):
        cmd.add_argument(
            "--pdf",
            type=Path,
            help="Save label to PDF instead of submitting to the default printer",
        )
    args = parser.parse_args()
    try:
        import keyring
    except ModuleNotFoundError:
        if unified:
            parser.exit(1, "Для работы с USB переустановите пакет Nearic с зависимостями станции.\n")
        parser.exit(
            1, "Сначала установите зависимости станции по инструкции в quickstart.md.\n"
        )
    os.umask(0o077)
    origin = getattr(args, "service_origin", None) or args.origin
    if not origin:
        with keyring_access():
            origin = keyring.get_password("nearic-station-profile", "origin")
    if (
        not origin and unified and args.command == "login"
        and not args.credential_stdin and sys.stdin.isatty()
    ):
        try:
            origin = input("HTTPS-адрес сервиса Nearic: ").strip()
        except (EOFError, KeyboardInterrupt):
            parser.exit(1, "\nВход отменён.\n")
    if not origin:
        parser.error(f"Сначала выполните {login_command} с HTTPS-адресом вашего сервиса.")
    origin = service_origin(origin)
    if args.command == "login":
        if args.credential_stdin:
            if sys.stdin.isatty():
                parser.error("Передайте допуск через канал стандартного ввода")
            payload = sys.stdin.read(4097)
            if len(payload) > 4096:
                parser.error("Слишком большой файл допуска")
            try:
                credential = json.loads(payload)
            except ValueError:
                parser.error("Не удалось прочитать допуск Nearic")
            token = (
                credential.get("stationToken") if isinstance(credential, dict) else None
            )
        else:
            if not sys.stdin.isatty():
                parser.error("Open a terminal to enter the station token")
            token = getpass.getpass("Служебный токен Nearic: ")
        try:
            binary(token, 32)
        except ValueError:
            parser.error("Проверьте формат служебного токена Nearic")
        try:
            service = Service(origin, token)
            try:
                identity = service.request("/station/v2/session")
                personal = True
            except urllib.error.HTTPError as exc:
                # Existing station tokens keep their v1 permissions.
                if exc.code not in (401, 404):
                    raise
                identity = service.request("/station/v1/session")
                personal = False
        except urllib.error.HTTPError as exc:
            if exc.code == 401:
                parser.exit(
                    1,
                    "Сервис отклонил служебный токен. Проверьте действующий допуск.\n",
                )
            raise
        if not isinstance(identity, dict) or not all(
            isinstance(identity.get(field), str)
            and identity[field].isprintable()
            and not identity[field].isspace()
            for field in (("operatorName",) if personal else ("stationCode", "operatorName"))
        ):
            raise ValueError("Unexpected station session response")
        with keyring_access():
            keyring.set_password("nearic-station", origin, "v2:" + token if personal else token)
            keyring.set_password("nearic-station-profile", "origin", origin)
        print(f"Вход выполнен. Оператор — {identity['operatorName'].strip()}.")
        print(f"Подключите колонку по USB и выполните {prepare_command}.")
        return
    with keyring_access():
        token = keyring.get_password("nearic-station", origin)
    if not token:
        parser.exit(
            1,
            f"Для этого сервиса сначала выполните {login_command} с его HTTPS-адресом.\n",
        )
    if token.startswith("v2:"):
        service = Service(origin, token[3:], api=PERSONAL_API)
    else:
        service = Service(origin, token)
    if args.command == "label":
        binary(args.operation, 16)
        reply = service.request(f"{service.api}/{args.operation}/label")
        check_reply(reply, args.operation)
    else:
        folder = Path.home() / ".nearic-station"
        folder.mkdir(exist_ok=True, mode=0o700)
        with (
            (folder / "usb.lock").open("a") as lock,
            contextlib.closing(sqlite3.connect(folder / "operations.db")) as db,
        ):
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            reply = prepare(
                service,
                station_port(args.port),
                args.public_key.resolve(strict=True),
                db,
            )
    print_label(reply, args.pdf)


if __name__ == "__main__":
    try:
        main()
    except (
        ValueError,
        OSError,
        KeyError,
        zipfile.BadZipFile,
        sqlite3.Error,
        subprocess.CalledProcessError,
    ) as exc:
        sys.exit(f"Preparation stopped: {exc}")
