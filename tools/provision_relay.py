#!/usr/bin/env python3
"""Copy a MageAI relay pairing file to an ES3C40P over its USB console."""

import argparse
import json
from pathlib import Path
import time

import serial

from screen_snapshot import read_frame


def send(port, value):
    frame = "@mageai " + json.dumps(value, separators=(",", ":"))
    port.write((frame + "\n").encode())


def wait_for(port, buffer, predicate, deadline):
    while frame := read_frame(port, buffer, deadline):
        if predicate(frame):
            return frame
    raise TimeoutError("The ESP32 did not confirm the relay change.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("pairing_file", nargs="?", type=Path)
    parser.add_argument("--clear", action="store_true")
    args = parser.parse_args()
    if args.clear == bool(args.pairing_file):
        parser.error("provide a pairing file or --clear")
    if args.pairing_file:
        profile = json.loads(args.pairing_file.read_text())
        keys = ("directorUrl", "relayHostId", "desktopPublicKeyB64", "resumeToken", "deviceToken")
        if not isinstance(profile, dict) or any(not isinstance(profile.get(key), str) for key in keys):
            parser.error("the pairing file is missing relay credentials")
        profile = {key: profile[key] for key in keys}

    with serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=3) as port:
        port.port = args.port
        port.dtr = port.rts = False
        port.open()
        buffer = bytearray()
        port.write(b"info\n")
        wait_for(port, buffer, lambda frame: "relayConfigured" in frame, time.monotonic() + 8)
        if args.clear:
            port.write(b"relay-clear\n")
        else:
            send(port, {"type": "relay-config", **profile})
        expected = "relay-cleared" if args.clear else "relay-configured"
        result = wait_for(
            port, buffer,
            lambda frame: frame.get("status") in {expected, "relay-config-error", "busy"},
            time.monotonic() + 12,
        )
        if result.get("status") != expected:
            raise RuntimeError("The ESP32 rejected the relay change. Finish its current operation first.")
        wait_for(
            port, buffer,
            lambda frame: frame.get("type") == "info"
            and frame.get("relayConfigured") is (not args.clear),
            time.monotonic() + 12,
        )
        if not args.clear:
            send(port, {"type": "relay-clock", "unix": int(time.time())})
        print("Relay pairing removed." if args.clear else "Relay pairing saved.")


if __name__ == "__main__":
    main()
