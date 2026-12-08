#!/usr/bin/env python3
"""Send a JSON app package over USB. Open My Apps → Import app on the device first."""

import argparse
import base64
import json
import time
from pathlib import Path

import serial


PREFIX = b"@mageai "
CHUNK_BYTES = 768
ERRORS = {
    "app-import-closed": "Open My Apps → Import app on the device, then retry.",
    "app-import-invalid": "The package is invalid or incompatible with this device.",
    "app-import-busy": "Check the import screen on the device.",
}


def send(port, command, expected):
    port.write(command + b"\n")
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        line = port.readline()
        if not line.startswith(PREFIX):
            continue
        try:
            status = json.loads(line[len(PREFIX):]).get("status")
        except ValueError:
            continue
        if status == expected:
            return
        if status in ERRORS:
            raise RuntimeError(ERRORS[status])
    raise RuntimeError("The device did not respond. Check the port and firmware version.")


def install(serial_port, package):
    with serial.Serial(port=None, baudrate=115200, timeout=0.25, write_timeout=3) as port:
        port.port = serial_port
        port.dtr = port.rts = False
        port.open()
        port.reset_input_buffer()
        send(port, f"\napp-import-begin {len(package)}".encode("ascii"), "app-import-ready")
        for offset in range(0, len(package), CHUNK_BYTES):
            part = package[offset:offset + CHUNK_BYTES]
            expected = "app-import-pending" if offset + len(part) == len(package) else "app-import-more"
            send(port, b"app-import-data " + base64.b64encode(part), expected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    try:
        with args.package.open("rb") as source:
            package = source.read(6001)
        if not 0 < len(package) <= 6000:
            raise ValueError("Choose a JSON app package of 1 to 6000 bytes.")
        install(args.port, package)
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"{error}\n")
    print("Package sent. Confirm the installation on your device.")


if __name__ == "__main__":
    main()
