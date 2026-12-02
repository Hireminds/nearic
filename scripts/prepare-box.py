#!/usr/bin/env python3
"""Exchange a single preparation request with a BOX on its USB serial port."""

import argparse
import base64
import binascii
import json
import sys
import time


def canonical_field(value, size):
    try:
        raw = base64.b64decode(value + "=" * (-len(value) % 4), altchars=b"-_", validate=True)
    except (ValueError, binascii.Error):
        raise argparse.ArgumentTypeError("expected unpadded base64url") from None
    if len(raw) != size or base64.urlsafe_b64encode(raw).decode().rstrip("=") != value:
        raise argparse.ArgumentTypeError(f"expected {size} bytes in unpadded base64url")
    return value


def exchange(port, device_id, operation_id, previous_key, timeout):
    frame = f"NEARIC_PREPARE_V1 {device_id} {operation_id} {previous_key}\n".encode("ascii")
    deadline = time.monotonic() + timeout
    next_send = 0
    line = bytearray()
    oversized = False
    while time.monotonic() < deadline:
        now = time.monotonic()
        if now >= next_send:
            port.write(frame)
            next_send = now + 1
        chunk = port.read(1)
        if chunk == b"\n":
            if not oversized:
                words = line.decode("ascii", errors="replace").split()
                if len(words) == 2 and words[0] == "NEARIC_PREPARE_ERROR_V1":
                    raise RuntimeError(f"BOX rejected preparation ({words[1]})")
                if len(words) == 4 and words[:3] == ["NEARIC_PREPARED_V1", device_id, operation_id]:
                    return {
                        "deviceId": device_id,
                        "operationId": operation_id,
                        "previousKeySha256": None if previous_key == "-" else previous_key,
                        "publicKey": canonical_field(words[3], 91),
                    }
            line.clear()
            oversized = False
        elif len(line) == 256:
            oversized = True
        elif not oversized:
            line.extend(chunk)
    raise RuntimeError("no preparation reply; repeat with the same operation ID")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    identifier_fields = {
        "--device-id": (16, True),
        "--operation-id": (16, True),
        "--previous-key-sha256": (32, False),
    }
    for name, (size, required) in identifier_fields.items():
        parser.add_argument(name, required=required, type=lambda value, size=size: canonical_field(value, size))
    parser.add_argument("--timeout", default=30, type=int, choices=range(1, 91), metavar="1–90")

    # argparse treats a separate value starting with '-' as an option. Bind
    # canonical identifiers to their flags before asking argparse to read them.
    arguments = sys.argv[1:]
    for index in reversed(range(len(arguments) - 1)):
        name, value = arguments[index : index + 2]
        field = identifier_fields.get(name)
        if field is None or not value.startswith("-"):
            continue
        try:
            canonical_field(value, field[0])
        except argparse.ArgumentTypeError:
            continue
        arguments[index : index + 2] = [f"{name}={value}"]
    args = parser.parse_args(arguments)

    try:
        import serial
    except ImportError:
        parser.exit(1, "The ESP-IDF Python environment includes pyserial. Activate it and retry.\n")

    try:
        with serial.Serial(baudrate=115200, timeout=0.2, write_timeout=1) as port:
            port.port = args.port
            port.dtr = False
            port.rts = False
            port.open()
            identity = exchange(
                port, args.device_id, args.operation_id, args.previous_key_sha256 or "-", args.timeout
            )
            print(json.dumps(identity))
    except (OSError, RuntimeError, argparse.ArgumentTypeError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
