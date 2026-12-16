#!/usr/bin/env python3
"""Copy a MageAI relay pairing file to a display board over its USB console."""

import argparse
import json
from pathlib import Path
import re
import time

from board_console import open_console
from screen_snapshot import read_frame


def send(port, value):
    frame = "@mageai " + json.dumps(value, separators=(",", ":"))
    port.write((frame + "\n").encode())


def wait_for(port, buffer, predicate, deadline):
    while frame := read_frame(port, buffer, deadline):
        if predicate(frame):
            return frame
    raise TimeoutError("The ESP32 did not confirm the relay change.")


def relay_profile(profile):
    keys = ("directorUrl", "relayHostId", "desktopPublicKeyB64", "resumeToken", "deviceToken")
    if not isinstance(profile, dict) or any(not isinstance(profile.get(key), str) for key in keys):
        raise ValueError("the pairing file is missing relay credentials")
    selected = {key: profile[key] for key in keys}
    if "voiceToken" in profile:
        voice = profile["voiceToken"]
        if not isinstance(voice, str) or not re.fullmatch(r"[0-9a-f]{64}", voice):
            raise ValueError("voiceToken must contain 64 lowercase hexadecimal characters")
        selected["voiceToken"] = voice
    return selected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("pairing_file", nargs="?", type=Path)
    parser.add_argument("--clear", action="store_true")
    args = parser.parse_args()
    if args.clear == bool(args.pairing_file):
        parser.error("provide a pairing file or --clear")
    if args.pairing_file:
        try:
            profile = relay_profile(json.loads(args.pairing_file.read_text()))
        except ValueError as exc:
            parser.error(str(exc))
        if "voiceToken" not in profile:
            print("No voiceToken. The previous pairing's voice token will be cleared.")

    with open_console(args.port, timeout=0.1) as port:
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
            if result.get("detail") == "unsaved-text":
                raise RuntimeError("Review drafts and voice notes on the board before changing the pairing.")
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
