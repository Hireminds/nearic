#!/usr/bin/env python3
"""Generate an ESP-IDF pilot profile from public HTTPS and Roughtime settings."""

import argparse
import ipaddress
import json
from pathlib import Path
import re
import ssl
from urllib.parse import urlsplit


CERTIFICATE = re.compile(r"-----BEGIN CERTIFICATE-----[a-zA-Z0-9+/=\s]+-----END CERTIFICATE-----")


def host(value):
    try:
        ipaddress.ip_address(value)
        return value
    except ValueError:
        labels = value.removesuffix(".").split(".")
        if len(value) <= 253 and all(re.fullmatch(r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?", label)
                                     for label in labels):
            return value
    raise argparse.ArgumentTypeError("expected a host name or IP address without a port")


def integer(maximum):
    def parse(value):
        result = int(value)
        if not 1 <= result <= maximum:
            raise argparse.ArgumentTypeError(f"expected 1–{maximum}")
        return result

    return parse


def roughtime_key(value):
    if not re.fullmatch(r"[a-fA-F0-9]{64}", value):
        raise argparse.ArgumentTypeError("expected a 32-byte Ed25519 public key in hex")
    return bytes.fromhex(value)


def registration_url(value):
    try:
        address = urlsplit(value)
        if not (address.scheme == "https" and address.hostname and address.netloc and address.path == "/box"):
            raise ValueError
        host(address.hostname)
        if address.port == 0:
            raise ValueError
    except (ValueError, argparse.ArgumentTypeError):
        raise argparse.ArgumentTypeError("expected an absolute HTTPS URL ending in /box") from None
    if len(value) > 96 or any(ord(char) < 33 or ord(char) > 126 or char in "@?#\\" for char in value):
        raise argparse.ArgumentTypeError("the /box URL cannot include credentials, query or fragment")
    if not value.startswith("https://"):
        raise argparse.ArgumentTypeError("the /box URL must begin with https://")
    return value


def ca_certificates(path):
    pem = path.read_text(encoding="ascii")
    certificates = CERTIFICATE.findall(pem)
    if not certificates or CERTIFICATE.sub("", pem).strip():
        raise ValueError("the HTTPS CA file must contain only PEM certificates")
    chain = "\n".join(certificates) + "\n"
    ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).load_verify_locations(cadata=chain)
    return chain


def header(args, ca):
    certificates = "\n".join("    " + json.dumps(line) for line in ca.splitlines(keepends=True))
    root_key = ", ".join(f"0x{byte:02x}" for byte in args.roughtime_root_key_hex)
    return f"""/* Generated Nearic pilot configuration. */
static const char nearic_pilot_ca_pem[] =
{certificates};

static const nearic_pilot_profile_t nearic_pilot_profile = {{
    .origin = {{
        .host = {json.dumps(args.https_host)},
        .port = {args.https_port},
        .ca_pem = nearic_pilot_ca_pem,
        .timeout_ms = {args.https_timeout_ms},
    }},
    .clock = {{
        .host = {json.dumps(args.roughtime_host)},
        .port = {args.roughtime_port},
        .root_key = {{{root_key}}},
        .max_radius_seconds = {args.roughtime_max_radius_seconds},
        .max_round_trip_ms = {args.roughtime_max_round_trip_ms},
    }},
    .registration_url = {json.dumps(args.registration_url)},
}};
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--https-host", required=True, type=host)
    parser.add_argument("--https-port", required=True, type=integer(65535))
    parser.add_argument("--https-ca", required=True, type=Path)
    parser.add_argument("--https-timeout-ms", required=True, type=integer(2**31 - 1))
    parser.add_argument("--roughtime-host", required=True, type=host)
    parser.add_argument("--roughtime-port", required=True, type=integer(65535))
    parser.add_argument("--roughtime-root-key-hex", required=True, type=roughtime_key)
    parser.add_argument("--roughtime-max-radius-seconds", required=True, type=integer(2**32 - 1))
    parser.add_argument("--roughtime-max-round-trip-ms", required=True, type=integer(2**32 - 1))
    parser.add_argument("--registration-url", required=True, type=registration_url)
    args = parser.parse_args()

    try:
        output = header(args, ca_certificates(args.https_ca))
        args.output.write_text(output, encoding="ascii")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
