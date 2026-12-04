#!/usr/bin/env python3
"""Prepare a Nearic over USB, or reprint a completed operation's label."""

import argparse
import base64
import contextlib
import fcntl
import getpass
import hashlib
import http.client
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
import uuid
import zipfile
from pathlib import Path

MODEL = "esp32-s3-box-3b"
API = "/station/v1/preparations"
PERSONAL_API = "/station/v2/preparations"
RESET_API = "/station/v2/resets"
LAYOUT = {
    "bootloader.bin": (0, 0x8000),
    "partition-table.bin": (0x8000, 0x1000),
    "ota-data.bin": (0xF000, 0x2000),
    "nearic.bin": (0x20000, 0x700000),
}
LIMIT = 12 * 1024 * 1024
AUTO_STATION = "NEARIC_STATION_AUTO_V1"
RELEASE_VERSION = r"\d+\.\d+\.\d+(?:-rc\.\d+)?"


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



def request_station_stage(service, path, body, stage, recovery):
    for attempt in range(1, 4):
        try:
            return service.request(path, body)
        except (OSError, http.client.IncompleteRead) as exc:
            cause = exc.reason if isinstance(exc, urllib.error.URLError) else exc
            tls_eof = isinstance(cause, ssl.SSLError) and (
                getattr(cause, "reason", None) == "UNEXPECTED_EOF_WHILE_READING"
            )
            if not isinstance(cause, (
                ssl.SSLEOFError, ConnectionResetError, TimeoutError,
                http.client.RemoteDisconnected, http.client.IncompleteRead,
            )) and not tls_eof:
                raise
            if attempt == 3:
                raise OSError(
                    f"Связь с сервисом прервалась трижды. Этап — {stage}. {recovery}"
                ) from exc
            print(f"Связь с сервисом прервалась. {stage.capitalize()}, попытка {attempt + 1}/3…",
                  file=sys.stderr, flush=True)
            time.sleep(attempt)


def request_reservation(service, body):
    return request_station_stage(
        service, service.api, body, "резервирование",
        "Запись прошивки ещё не началась. Повторите ту же команду.",
    )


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
    flash_args = args[:6] + [
        field
        for name, (addr, _) in LAYOUT.items()
        for field in (hex(addr), str(work / name))
    ]
    auto = (AUTO_STATION.encode("ascii") + b"\0") in app
    if auto and len(app) % 4096:
        raise ValueError("Automatic station firmware must contain whole signed flash blocks")
    return flash_args, auto


def usb_reply(port_name, frame, prefix, length, timeout, *, reconnect=False):
    import serial

    deadline = time.monotonic() + timeout
    with serial.Serial(baudrate=115200, timeout=0.4, write_timeout=2) as port:
        port.dtr = False
        port.rts = False
        next_send = 0
        partial = b""
        while time.monotonic() < deadline:
            try:
                if not port.is_open:
                    port.port = reconnect_port(port_name) if reconnect else port_name
                    port.open()
                    next_send = 0
                if time.monotonic() >= next_send:
                    port.write(frame.encode("ascii") + b"\n")
                    next_send = time.monotonic() + 1
                partial += port.read_until(size=400 - len(partial))
            except serial.SerialException:
                port.close()
                partial = b""
                time.sleep(0.4)
                continue
            if not partial.endswith(b"\n"):
                if len(partial) >= 400:
                    partial = b""
                continue
            words = partial.decode("ascii", errors="replace").split()
            partial = b""
            if words[:1] == ["NEARIC_PREPARE_ERROR_V1"]:
                raise ValueError(
                    "Device refused the preparation. Check board, firmware version and previous identity."
                )
            if words[: len(prefix)] == prefix and len(words) == length:
                return words
    return None


def device_proof(port, frame, prefix, *, auto):
    reply = usb_reply(port, frame, prefix, len(prefix) + 2, 70, reconnect=True)
    if reply is None:
        hint = (
            "Проверьте USB-подключение." if auto else
            "Проверьте USB и удерживайте Config при запуске старой прошивки."
        )
        raise ValueError(f"BOX не ответил на запрос подготовки. {hint} Повторите ту же команду.")
    public, proof = reply[-2:]
    binary(public, 91)
    if not re.fullmatch(r"[A-Za-z0-9_-]{12,96}", proof):
        raise ValueError("Malformed USB proof")
    return public, proof


def station_ports():
    from serial.tools.list_ports import comports

    return [item.device for item in comports() if (item.vid, item.pid) == (0x303A, 0x1001)]


def reconnect_port(original):
    if os.path.exists(original):
        return original
    ports = station_ports()
    return ports[0] if len(ports) == 1 else original


def station_port(port):
    if port:
        return port
    ports = station_ports()
    if len(ports) != 1:
        raise ValueError(
            "Specify --port when exactly one Nearic USB port cannot be selected"
        )
    return ports[0]


def live_mac(port):
    reply = usb_reply(port, AUTO_STATION, [AUTO_STATION], 3, 2)
    if reply and re.fullmatch(r"[0-9a-f]{12}", reply[1]) and re.fullmatch(RELEASE_VERSION, reply[2]):
        return reply[1]
    return None


def running_image_matches(port, mac, release, *, after_reset=False):
    prefix = [AUTO_STATION, mac, release["version"]]
    reply = usb_reply(
        port, f'{AUTO_STATION} {release["appSize"]}', prefix, 5,
        25 if after_reset else 5, reconnect=after_reset,
    )
    return bool(
        reply and re.fullmatch(r"0x[0-9a-f]+", reply[3])
        and int(reply[3], 16) == LAYOUT["nearic.bin"][0]
        and reply[4] == release["appSha256"]
    )


@contextlib.contextmanager
def station_bootloader(port, expected_mac):
    import esptool

    chip = esptool.detect_chip(port)
    try:
        if chip.CHIP_NAME != "ESP32-S3":
            raise ValueError("Expected ESP32-S3")
        chip.flash_spi_attach(0)
        if (chip.flash_id() >> 16) != 0x18:
            raise ValueError("Expected supported ESP32-S3 board with 16 MB flash")
        mac = bytes(chip.read_mac()).hex()
        if expected_mac is not None and mac != expected_mac:
            raise ValueError("BOX switched during preparation. Reconnect the original device and repeat.")
        yield chip, mac
    finally:
        chip._port.close()


def flash_matches(chip, args):
    import esptool

    try:
        # The pinned esptool applies the same flash header and padding as write_flash.
        # The ESP32-S3 can compare flash without installing or replacing a stub.
        esptool.main(
            ["--chip", "esp32s3", "--no-stub", "--after", "no_reset_stub", "verify_flash", *args],
            esp=chip,
        )
    except esptool.FatalError as exc:
        if str(exc) != "Verify failed.":
            raise
        return False
    return True


def request_challenge(service, path, mac, release, device, operation):
    challenge = request_station_stage(
        service, path + "/challenge", {}, "запрос подтверждения", "Повторите ту же команду.",
    )
    binary(challenge["challengeId"], 16)
    binary(challenge["challenge"], 32)
    prefix = ["NEARIC_STATION_OK_V1", mac, release["version"], device, operation]
    frame = " ".join([
        "NEARIC_STATION_V1", *prefix[1:], challenge["challengeId"], challenge["challenge"],
        b64(bytes.fromhex(release["appSha256"])),
    ])
    return challenge["challengeId"], prefix, frame


def prepare(service, port, public_key, db):
    import esptool

    with contextlib.ExitStack() as hardware:
        chip = None
        mac = live_mac(port)
        running_auto = mac is not None
        if mac is None:
            chip, mac = hardware.enter_context(station_bootloader(port, None))
        reply = reserve(service, db, mac)
        operation, device = reply["operationId"], reply["deviceId"]
        path = f"{service.api}/{operation}"
        print("Operation", operation, flush=True)
        if reply["status"] == "ready":
            if chip is not None:
                chip.hard_reset()
            label = service.request(path + "/label")
            check_reply(label, operation, device)
            return label
        if reply["status"] != "reserved":
            raise ValueError("Unknown preparation state")
        release = reply["release"]
        version = release["version"]
        if (
            not re.fullmatch(RELEASE_VERSION, version)
            or len(version) > 31
            or release["bundle"]["path"] != path + "/bundle"
        ):
            raise ValueError("Invalid release or bundle location")
        with tempfile.TemporaryDirectory() as temp:
            args, auto = verify_bundle(
                service.request(path + "/bundle", archive=True),
                release,
                Path(temp),
                public_key,
            )
            if not (auto and running_auto and running_image_matches(port, mac, release)):
                if chip is None:
                    chip, _ = hardware.enter_context(station_bootloader(port, mac))
                if not flash_matches(chip, args):
                    if not auto:
                        print("Отпустите Config на время записи.", flush=True)
                    print("Записываем проверенную прошивку…", flush=True)
                    esptool.main(
                        ["--chip", "esp32s3", "--after", "no_reset_stub", "write_flash", *args],
                        esp=chip,
                    )

        # The challenge expires and is tied to the current operator. Request it
        # after any write and before releasing the chip from the bootloader.
        try:
            challenge_id, prefix, frame = request_challenge(
                service, path, mac, release, device, operation,
            )
            if chip is not None and not auto:
                print("При запуске удерживайте Config до появления экрана подготовки по USB.", flush=True)
        finally:
            if chip is not None:
                chip.hard_reset()
                hardware.close()
        if auto and chip is not None and not running_image_matches(
            port, mac, release, after_reset=True,
        ):
            raise ValueError(
                "BOX не подтвердил запуск проверенного выпуска. Проверьте USB и повторите ту же команду."
            )

    public, proof = device_proof(port, frame, prefix, auto=auto)
    label = request_station_stage(
        service,
        path + "/complete",
        {"challengeId": challenge_id, "publicKey": public, "proof": proof},
        "завершение подготовки", "Повторите ту же команду для получения этикетки.",
    )
    check_reply(label, operation, device)
    return label


def reset_status(reply, hardware, *, expected=None, request_id=None):
    if reply.get("hardwareId") != hardware:
        raise ValueError("Сервис вернул другую колонку.")
    for field in ("operationId", "deviceId"):
        binary(reply[field], 16)
    if not re.fullmatch(r"[A-Za-z0-9-]{1,32}", reply["serial"]):
        raise ValueError("Некорректный серийный номер колонки.")
    release = reply["release"]
    digest = release["bundle"]["sha256"]
    if (not re.fullmatch(RELEASE_VERSION, release["version"]) or len(release["version"]) > 31
            or not re.fullmatch(r"[0-9a-f]{64}", digest)):
        raise ValueError("Некорректный выпуск для сброса.")
    if expected is not None and (
        any(reply[field] != expected[field] for field in ("serial", "deviceId", "operationId")) or
        digest != expected["release"]["bundle"]["sha256"]
    ):
        raise ValueError("Во время сброса изменились колонка или выпуск.")
    if reply["status"] == "available" and request_id is None:
        return reply
    identifier = reply["requestId"]
    if (reply["status"] not in ("pending", "flashed", "ready")
            or str(uuid.UUID(identifier)) != identifier
            or (request_id is not None and identifier != request_id)):
        raise ValueError("Сервис вернул другую операцию сброса.")
    binary(reply["proofOperationId"], 16)
    if expected is not None and "proofOperationId" in expected and (
        reply["proofOperationId"] != expected["proofOperationId"]
    ):
        raise ValueError("Изменилась операция подтверждения ключа.")
    if reply["status"] == "ready":
        label = reply["label"]
        if label.get("serial") != reply["serial"] or label.get("qrPayload") != reply["deviceId"]:
            raise ValueError("Результат сброса относится к другой колонке.")
    return reply


def reset_stage(service, path, body, stage):
    return request_station_stage(service, path, body, stage, "Подключите ту же колонку и повторите reset.")


def confirm_reset(preview):
    serial = preview["serial"]
    print(f"Колонка {serial}. Будет установлена прошивка {preview['release']['version']}.")
    print("Будут удалены настройки Wi-Fi, ключ колонки и привязка к аккаунту. "
          "Прежний владелец и его разговоры потеряют доступ.")
    if not sys.stdin.isatty():
        raise ValueError("Для нового сброса откройте интерактивный терминал.")
    try:
        answer = input("Чтобы начать сброс, введите серийный номер: ").strip()
    except (EOFError, KeyboardInterrupt):
        answer = ""
    if answer != serial:
        raise ValueError("Сброс отменён.")


def station_error_code(error):
    try:
        message = json.loads(error.read(4096))
    except (ValueError, OSError):
        return None
    return message.get("error") if isinstance(message, dict) else None


def reset_preview(service, db, chip, params):
    path = RESET_API + "/preview"
    hardware = params["hardwareId"]
    try:
        reply = service.request(path, params)
    except urllib.error.HTTPError as exc:
        code = station_error_code(exc)
        if exc.code == 409 and code == "legacy_unresolved":
            raise ValueError("Сначала сверьте эту колонку по этикетке и журналу станции. "
                             "Сброс остановлен до стирания.") from exc
        if exc.code != 404 or code != "preparation_not_found":
            raise
        if bytes(chip.read_mac()).hex() != hardware["value"]:
            raise ValueError("Перед резервированием изменилась подключённая колонка.")
        print("Колонка впервые в реестре. Запрашиваем её серийный номер.", flush=True)
        reservation = reserve(service, db, hardware["value"])
        reply = service.request(path, params)
        check_reply(reply, reservation["operationId"], reservation["deviceId"])
    return reset_status(reply, hardware)


def reset_operation(service, db, chip, hardware):
    board = (service.origin, hardware["value"])
    with db:
        db.execute("CREATE TABLE IF NOT EXISTS reset_request("
                   "origin TEXT, mac TEXT, request_id TEXT, digest TEXT, PRIMARY KEY(origin,mac))")
    previous = db.execute("SELECT request_id,digest FROM reset_request WHERE origin=? AND mac=?", board).fetchone()
    params = {"model": MODEL, "hardwareId": hardware}
    preview = reset_preview(service, db, chip, params)
    digest = preview["release"]["bundle"]["sha256"]
    if preview["status"] != "available":
        request_id = preview["requestId"]
    else:
        if previous:
            # A lost final response must report the original success, even if the
            # next admitted release changed. A missing UUID never authorized a wipe.
            try:
                result = service.request(f"{RESET_API}/{previous[0]}")
            except urllib.error.HTTPError as exc:
                if exc.code != 404:
                    raise
            else:
                result = reset_status(result, hardware, request_id=previous[0])
                if (result["deviceId"] != preview["deviceId"] or result["serial"] != preview["serial"]
                        or result["release"]["bundle"]["sha256"] != previous[1]):
                    raise ValueError("Журнал сброса относится к другой колонке или выпуску.")
                return result
        if previous and previous[1] == digest:
            request_id = previous[0]
        else:
            confirm_reset(preview)
            request_id = str(uuid.uuid4())
    with db:
        db.execute("INSERT OR REPLACE INTO reset_request VALUES(?,?,?,?)", (*board, request_id, digest))
    if preview["status"] != "available":
        return preview
    if bytes(chip.read_mac()).hex() != hardware["value"]:
        raise ValueError("Перед подтверждением сброса изменилась подключённая колонка.")
    reply = reset_stage(service, RESET_API, {**params, "requestId": request_id,
                        "expectedBundleSha256": digest}, "подтверждение сброса")
    return reset_status(reply, hardware, expected=preview, request_id=request_id)


def install_reset_image(service, db, chip, state, args):
    import esptool

    board = (service.origin, state["hardwareId"]["value"])
    receipt = (state["requestId"], state["release"]["bundle"]["sha256"])
    with db:
        db.execute("CREATE TABLE IF NOT EXISTS reset_write("
                   "origin TEXT, mac TEXT, request_id TEXT, digest TEXT, PRIMARY KEY(origin,mac))")
    saved = db.execute("SELECT request_id,digest FROM reset_write WHERE origin=? AND mac=?", board).fetchone()
    # The receipt proves this reset already erased flash. Verify the immutable
    # app on the same chip; the OTA selector may legitimately change on boot.
    if saved != receipt or not flash_matches(chip, args[:6] + args[-2:]):
        print("Очищаем память колонки и записываем проверенную прошивку…", flush=True)
        esptool.main(["--chip", "esp32s3", "--after", "no_reset_stub",
                      "write_flash", "--erase-all", *args], esp=chip)
        with db:
            db.execute("INSERT OR REPLACE INTO reset_write VALUES(?,?,?,?)", (*board, *receipt))


def reset(service, port, public_key, db):

    if service.api != PERSONAL_API:
        raise ValueError("Для сброса нужен персональный допуск оператора.")
    service.request("/station/v2/session")
    with station_bootloader(port, None) as (chip, mac):
        try:
            hardware = {"kind": "esp32-base-mac", "value": mac}
            # esptool refuses a full erase on boards with fused flash protection.
            # Detect that before severing a working owner's access at the service.
            if chip.secure_download_mode or chip.get_flash_encryption_enabled() or chip.get_secure_boot_enabled():
                raise ValueError("Защита flash этой платы исключает полное стирание через USB.")
            state = reset_operation(service, db, chip, hardware)
            path = f"{RESET_API}/{state['requestId']}"
            release = state["release"]
            if state["status"] != "ready":
                if release["bundle"]["path"] != path + "/bundle":
                    raise ValueError("Некорректный адрес комплекта для сброса.")
                with tempfile.TemporaryDirectory() as temp:
                    args, auto = verify_bundle(service.request(path + "/bundle", archive=True),
                                               release, Path(temp), public_key)
                    current = reset_status(service.request(path), hardware, expected=state,
                                           request_id=state["requestId"])
                    if bytes(chip.read_mac()).hex() != mac:
                        raise ValueError("Перед записью изменилась подключённая колонка.")
                    if current["status"] == "pending":
                        install_reset_image(service, db, chip, current, args)
                        result = reset_stage(service, path + "/flashed", {}, "подтверждение записи")
                        current = reset_status(result, hardware, expected=state, request_id=state["requestId"])
                    if current["status"] not in ("flashed", "ready"):
                        raise ValueError("Сервис не подтвердил запись прошивки.")
                    state = current
                if state["status"] == "flashed":
                    challenge_id, prefix, frame = request_challenge(
                        service, path, mac, release, state["deviceId"], state["proofOperationId"],
                    )
                    if not auto:
                        print("Удерживайте Config при запуске этой версии прошивки.", flush=True)
        finally:
            chip.hard_reset()
    if state["status"] == "flashed":
        if auto and not running_image_matches(port, mac, release, after_reset=True):
            raise ValueError("Колонка не подтвердила запуск проверенного выпуска. Проверьте USB и повторите reset.")
        key, proof = device_proof(port, frame, prefix, auto=auto)
        result = reset_stage(service, path + "/complete", {
            "challengeId": challenge_id, "publicKey": key, "proof": proof,
        }, "завершение сброса")
        state = reset_status(result, hardware, expected=state, request_id=state["requestId"])
    if state["status"] != "ready":
        raise ValueError("Сервис не подтвердил новый ключ колонки.")
    print(f"Колонка {state['serial']} сброшена. Начните настройку Wi-Fi на её экране.", flush=True)
    with db:
        db.execute("DELETE FROM reset_request WHERE origin=? AND mac=? AND request_id=?",
                   (service.origin, mac, state["requestId"]))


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
    reset_cmd = commands.add_parser("reset", help="Сбросить подключённую колонку до первого запуска")
    if unified:
        reset_cmd.prog = "nearic operator reset"
    for command in (prepare_cmd, reset_cmd):
        command.add_argument("--port", help="Override automatic selection of a single connected BOX")
    for command in (prepare_cmd, reset_cmd):
        command.add_argument(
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
        if unified:
            parser.error(f"Сначала выполните {login_command}.")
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
        if unified:
            parser.exit(1, f"Сначала выполните {login_command}. Для отдельного сервера укажите его адрес при входе.\n")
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
            if args.command == "reset":
                reset(service, station_port(args.port), args.public_key.resolve(strict=True), db)
                return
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
