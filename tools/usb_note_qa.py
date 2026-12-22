"""Relay ONE manually started Y2 QA recording over USB to a local Studio.
No pairing credentials, audio files, or requests to the configured remote endpoint.
"""
import argparse
import base64
import http.client
import json
import struct
import time

from board_console import open_console
from screen_snapshot import read_frame


def local_request(port, path, payload=None):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
    try:
        client.request("GET" if payload is None else "POST", path, payload, {
            "Content-Type": "application/vnd.mageai.opus", "X-MageAI-Speech-Mode": "note",
        })
        response = client.getresponse()
        if response.status != 200:
            raise RuntimeError(f"local Studio returned HTTP {response.status}")
        return json.loads(response.read(16384))
    finally:
        client.close()


def transcribe(device, port, resume=False):
    if not local_request(port, "/ready").get("ready"):
        raise RuntimeError("local Studio not ready")
    with open_console(device, timeout=0.2) as link:
        def send(line):
            data = (line + "\n").encode()
            if len(data) > 2048:
                raise ValueError("USB response exceeds console limit")
            link.write(data)

        buffer = bytearray()

        def read():
            return read_frame(link, buffer, time.monotonic() + 0.2) or {}

        def expect(command, expected):
            until = time.monotonic() + 5
            while time.monotonic() < until:
                send(command)
                deadline = time.monotonic() + 0.8
                while time.monotonic() < deadline:
                    if read().get("status") == expected:
                        return
            raise RuntimeError(f"No {expected} from Y2")

        job = index = 0
        encoded = bytearray()
        next_get = 0
        replied = 0
        expect("ping", "pong")
        try:
            if resume:
                print("Waiting for existing USB note. Tap retry if paused.", flush=True)
            else:
                expect("qa-note-arm", "qa-note-ready")
                print("Ready for one local voice note", flush=True)
            until = time.monotonic() + 540
            last_seen = time.monotonic()
            waiting = not resume
            next_ping = last_seen + 2
            while time.monotonic() < until:
                # Small status replies can arrive in bursts on an idle USB port.
                if time.monotonic() - last_seen > (60 if waiting else 12):
                    raise RuntimeError("Lost USB connection")
                if time.monotonic() >= next_ping:
                    # USB presence can flap even while the serial port stays open.
                    # Refresh only before the first note, never during a retry.
                    send("qa-note-arm" if waiting else "ping")
                    if waiting:
                        send("info")
                    next_ping = time.monotonic() + 2
                if time.monotonic() >= next_get:
                    send(f"qa-note-get {job} {index}")
                    next_get = time.monotonic() + 0.45
                msg = read()
                status = msg.get("status", "")
                if (status.startswith("note-") or msg.get("type") == "qa-note-opus"
                        or (msg.get("type") == "info" and msg.get("notePending"))):
                    waiting = False
                if status == "qa-note-ready" or (not waiting and msg):
                    last_seen = time.monotonic()
                if msg.get("type") == "studio-note-metrics":
                    raise RuntimeError("Local USB mode inactive")
                if status.startswith("note-"):
                    print(status, flush=True)
                    if status == "note-recording":
                        until = time.monotonic() + 120
                    elif status in ("note-complete", "note-interrupted", "note-pending"):
                        return status == "note-complete" and bool(replied)
                if msg.get("type") == "qa-note-metrics":
                    print(json.dumps(msg), flush=True)
                if msg.get("type") != "qa-note-opus":
                    continue
                if msg["index"] != index or msg["job"] == replied or job not in (0, msg["job"]):
                    continue
                job = msg["job"]
                packet = base64.b64decode(msg["data"], validate=True)
                if not 0 < len(packet) <= 512 or not index < msg["frames"] <= 134:
                    raise ValueError("malformed packet")
                encoded.extend(struct.pack(">H", len(packet)) + packet)
                index += 1
                if index == msg["frames"]:
                    samples = msg["samples"]
                    if not 4000 <= samples <= 128000 or (samples + 959) // 960 != index:
                        raise ValueError("inconsistent sample count")
                    encoded.extend(struct.pack(">HI", 0, samples))
                    result = local_request(port, "/transcribe", bytes(encoded))
                    if result.get("audioSamples") != samples or not isinstance(result.get("transcript"), str):
                        raise ValueError("invalid Studio response")
                    reply = {k: result[k] for k in ("transcript", "audioSamples", "speechResult", "inferenceMs", "decodeMs")}
                    reply["job"] = job
                    send("qa-note-reply " + json.dumps(reply, ensure_ascii=False, separators=(",", ":")))
                    print("Studio", job, index, samples, result["speechResult"], flush=True)
                    replied = job
                    job = index = 0
                    encoded.clear()
                    next_get = 0
                elif index % 6 == 0:
                    next_get = 0
        finally:
            if not resume:
                send("qa-note-off")
    return False


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device")
    parser.add_argument("--port", type=int, default=16884)
    parser.add_argument("--resume", action="store_true", help="resume a pending USB note without arming a new recording")
    args = parser.parse_args()
    raise SystemExit(0 if transcribe(args.device, args.port, args.resume) else 1)
