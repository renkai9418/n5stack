#!/usr/bin/env python3
"""Provision a Studio voice-device token through the attached board's USB console."""
import argparse
import json
from pathlib import Path
import re
import time

from board_console import open_console
from screen_snapshot import read_frame


def configure(port, token):
    buffer = bytearray()
    body = json.dumps({"type": "studio-config", "deviceToken": token}, separators=(",", ":"))
    port.write(b"\n@mageai " + body.encode() + b"\n")
    deadline = time.monotonic() + 8
    while (frame := read_frame(port, buffer, deadline)) is not None:
        if frame.get("status") == "studio-configured":
            return
        if frame.get("status") == "studio-config-error":
            if frame.get("detail") == "unsaved-text":
                raise RuntimeError("Review drafts and voice notes on the board before configuring Studio.")
            raise RuntimeError("The board could not store the Studio token.")
    raise TimeoutError("The board did not acknowledge the Studio token.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("credentials", type=Path)
    args = parser.parse_args()
    token = json.loads(args.credentials.read_text(encoding="utf-8"))["deviceToken"]
    if not isinstance(token, str) or re.fullmatch(r"[a-f0-9]{64}", token) is None:
        parser.error("credentials must contain a valid deviceToken")
    with open_console(args.port, timeout=0.15) as port:
        configure(port, token)
    print("Studio voice token saved. The board is restarting.")


if __name__ == "__main__":
    main()
