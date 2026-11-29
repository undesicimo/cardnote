#!/usr/bin/env python3
"""Configure a running CardNote device over its USB serial port."""

import argparse
import getpass
import ipaddress
import os
import re
import sys
import time
from pathlib import Path
from urllib.parse import urlsplit

import serial


def encode(value):
    return value.hex() or "-"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="USB serial port")
    parser.add_argument("--server", required=True, help="Server origin, such as http://192.168.1.10:8765")
    parser.add_argument("--ssid", help="2.4 GHz network name")
    parser.add_argument("--ca", type=Path, help="Trusted PEM CA certificate for an HTTPS server")
    parser.add_argument("--keep-wifi", action="store_true", help="Keep the saved Wi-Fi settings and device token")
    args = parser.parse_args()
    origin = args.server.rstrip("/")
    try:
        parsed = urlsplit(origin)
        port = parsed.port
    except ValueError as error:
        parser.error(str(error))
    if (
        parsed.scheme not in {"http", "https"} or not parsed.hostname or parsed.username
        or parsed.password or parsed.path or parsed.query or parsed.fragment or port == 0
        or not re.fullmatch(r"[A-Za-z0-9.-]+", parsed.hostname) or len(origin) > 192
    ):
        parser.error("Use an HTTP or HTTPS origin with a host and optional port")
    if parsed.scheme == "http":
        private_networks = ["10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"]
        try:
            address = ipaddress.IPv4Address(parsed.hostname)
        except ipaddress.AddressValueError:
            parser.error("HTTP requires a literal private IPv4 address")
        if not any(address in ipaddress.IPv4Network(network) for network in private_networks):
            parser.error("HTTP requires a literal private IPv4 address")
        if args.ca:
            parser.error("Use --ca with an HTTPS origin")
        certificate = b""
    else:
        if not args.ca:
            parser.error("Supply --ca for HTTPS")
        certificate = args.ca.read_bytes()
        if not 1 <= len(certificate) <= 2048 or b"-----BEGIN CERTIFICATE-----" not in certificate:
            parser.error("Supply a PEM CA certificate up to 2048 bytes")

    if args.keep_wifi:
        if args.ssid:
            parser.error("--keep-wifi keeps the saved network name")
        command = "CARDNOTE_SET_SERVER"
        values = (origin.encode(), certificate)
    else:
        ssid = (args.ssid or input("Wi-Fi network name: ")).encode()
        password = getpass.getpass("Wi-Fi password (blank for open Wi-Fi): ").encode()
        token = (os.environ.get("CARDNOTE_DEVICE_TOKEN") or getpass.getpass("CardNote device token: ")).encode()
        if not 1 <= len(ssid) <= 32 or b"\x00" in ssid:
            parser.error("Wi-Fi network names must contain 1–32 bytes")
        if password and (
            not (8 <= len(password) <= 63 and password.isascii())
            and not re.fullmatch(rb"[a-fA-F0-9]{64}", password)
        ):
            parser.error("Supply an 8–63 character Wi-Fi passphrase or a 64-digit hex key")
        if not re.fullmatch(rb"[A-Za-z0-9]{32,96}", token):
            parser.error("The device token must contain 32–96 ASCII letters or digits")
        command = "CARDNOTE_SET"
        values = (ssid, password, origin.encode(), token, certificate)
    connection = serial.Serial(port=None, baudrate=115200, timeout=0.5, write_timeout=4)
    connection.dtr = True
    connection.rts = False
    connection.port = args.port
    with connection:
        connection.reset_input_buffer()
        wire = (command + " " + " ".join(encode(value) for value in values) + "\n").encode("ascii")
        # Arduino's hardware USB CDC uses a 256-byte receive queue. Pace
        # provisioning so a long password or certificate cannot overflow it.
        for offset in range(0, len(wire), 32):
            connection.write(wire[offset:offset + 32])
            connection.flush()
            time.sleep(0.015)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            response = connection.readline().strip()
            if response == b"CARDNOTE_OK":
                print(f"Saved receiver {origin}. Check the device for Wi-Fi status.")
                return 0
            if response == b"CARDNOTE_INVALID_CONFIG":
                print("The device rejected the settings.", file=sys.stderr)
                return 1
    print("No setup reply from CardNote. Check the USB port and leave the device on its home screen.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
