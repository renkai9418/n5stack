#!/usr/bin/env python3
"""Relay the dev board's serial requests to the local MageAI workstation."""
import argparse
import base64
import binascii
import http.client
import json
import os
import re
import sys
import threading
import time
import uuid
from urllib.parse import urlencode

import serial

PREFIX = b"@mageai "
SESSION_ID = re.compile(r"[0-9a-f]{32}")
AUDIO_MAX_BYTES = 16_000 * 2 * 8
OPERATION_ID = re.compile(r"[0-9]{13}-[0-9a-f]{32}")


class Workstation:
    def __init__(self, port, token):
        self.port = port
        self.headers = {"Authorization": f"Bearer {token}", "Content-Type": "application/json"}
        self.last_send = {}

    def call(self, path, body=None, *, prefix="/v1/sessions"):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=35)
        try:
            connection.request(
                "POST" if body is not None else "GET",
                f"{prefix}{path}",
                body=body if isinstance(body, bytes) else None if body is None else json.dumps(body).encode("utf-8"),
                headers={**self.headers, "Content-Type": "application/octet-stream"} if isinstance(body, bytes) else self.headers,
            )
            response = connection.getresponse()
            data = json.loads(response.read(2 * 1024 * 1024))
            if response.status >= 400:
                raise RuntimeError(str(data.get("error", f"HTTP {response.status}")))
            return data
        finally:
            connection.close()

    def transcribe(self, pcm, session):
        try:
            return self.call("/transcribe", pcm, prefix="/v1")
        except RuntimeError as error:
            if session and str(error) == "not-found":
                return self.call(f"/{session}/transcribe", pcm)
            raise

    def handle(self, frame):
        action = frame.get("action")
        session = frame.get("session")
        if action == "list":
            return self.call("")
        if not isinstance(session, str) or not SESSION_ID.fullmatch(session):
            raise ValueError("invalid-session")
        if action == "history":
            return self.call(f"/{session}/history")
        if action == "receipt":
            request_id = frame.get("text") or self.last_send.get(session, "")
            if not isinstance(request_id, str) or not OPERATION_ID.fullmatch(request_id):
                raise ValueError("Supply a request ID with receipt <request-id>.")
            return self.call(f"/{session}/receipt?" + urlencode({"requestId": request_id}))
        if action not in ("send", "cancel"):
            raise ValueError("unsupported-action")
        history = self.call(f"/{session}/history")
        fence = history.get("fence")
        if type(fence) is not int:
            raise RuntimeError("session-not-writable")
        request_id = f"{time.time_ns() // 1_000_000}-{uuid.uuid4().hex}"
        body = {"fence": fence, "requestId": request_id}
        if action == "cancel":
            turn_id = history["turn"].get("turnId")
            if not turn_id:
                raise RuntimeError("no-active-turn")
            return self.call(f"/{session}/cancel", {**body, "turnId": turn_id})
        text = frame.get("text")
        if not isinstance(text, str) or not text.strip() or len(text.encode("utf-8")) >= 1024:
            raise ValueError("invalid-draft")
        self.last_send[session] = request_id
        print(f"Request ID: {request_id}", flush=True)
        return self.call(f"/{session}/send", {**body, "text": text})


def print_frame(frame):
    print(json.dumps(frame, ensure_ascii=False, indent=2), flush=True)


def board_records(result):
    for session in result.get("sessions", []):
        yield {
            "kind": "session",
            "id": session["id"],
            "title": session["title"],
            "project": session["project"],
        }
    if "turn" in result:
        yield {"kind": "turn", "state": result["turn"]["state"]}
    for message in result.get("messages", [])[-12:]:
        text = message["text"]
        yield {"kind": "message", "role": message["role"], "text": text[:180], "truncated": len(text) > 180}
    if "transcript" in result:
        yield {"kind": "transcript", "text": result["transcript"]}
    if "requestId" in result or "cancelled" in result:
        yield {"kind": "receipt", **result}


def service_board(port, send, workstation, stopped):
    buffer = bytearray()
    pending = None
    transfer = None

    def respond(seq, kind, **fields):
        response = {"type": kind, "seq": seq, **fields}
        send(PREFIX + json.dumps(response, ensure_ascii=False).encode("utf-8") + b"\n")

    def advance():
        nonlocal pending
        seq, records, detail = pending
        record = next(records, None)
        if record is None:
            pending = None
            respond(seq, "reply", detail=detail)
        else:
            respond(seq, "data", data=record)

    while not stopped.is_set():
        buffer.extend(port.read_until(b"\n", size=16 * 1024))
        if len(buffer) > 16 * 1024:
            buffer.clear()
            continue
        if not buffer.endswith(b"\n"):
            continue
        line = bytes(buffer)
        buffer.clear()
        if not line.startswith(PREFIX):
            continue
        try:
            frame = json.loads(line[len(PREFIX):])
        except ValueError:
            continue
        if not isinstance(frame, dict):
            continue
        seq = frame.get("seq")
        kind = frame.get("type")
        if kind in ("audio", "audio-end"):
            if not transfer or transfer[0] != seq:
                continue
            _, session, pcm = transfer
            try:
                if frame.get("offset") != len(pcm):
                    raise ValueError("audio-out-of-order")
                if kind == "audio":
                    chunk = base64.b64decode(frame.get("base64", ""), validate=True)
                    if not 0 < len(chunk) <= 768 or len(chunk) % 2 or len(pcm) + len(chunk) > AUDIO_MAX_BYTES:
                        raise ValueError("invalid-audio-chunk")
                    pcm.extend(chunk)
                    respond(seq, "audio-ack", offset=len(pcm))
                    continue
                transfer = None
                result = workstation.transcribe(bytes(pcm), session)
                pending = (seq, board_records(result), "ok")
                advance()
            except (OSError, http.client.HTTPException, RuntimeError, ValueError, TypeError, binascii.Error) as error:
                transfer = None
                respond(seq, "reply", detail=str(error)[:180])
            continue
        if kind != "request":
            print_frame(frame)
            # The board echoes each received record. Wait for that echo before writing again.
            if pending and frame.get("type") == "device-data" and seq == pending[0]:
                advance()
            continue
        if type(seq) is not int or not 0 < seq <= 0xFFFFFFFF:
            continue
        pending = None
        transfer = None
        if workstation is None:
            respond(seq, "reply", detail="Local workstation token is missing.")
            continue
        if frame.get("action") == "transcribe":
            session = frame.get("session", "")
            if not isinstance(session, str) or (session and not SESSION_ID.fullmatch(session)):
                respond(seq, "reply", detail="invalid-session")
            else:
                transfer = (seq, session, bytearray())
                respond(seq, "audio-ack", offset=0)
            continue
        try:
            result = workstation.handle(frame)
        except (OSError, http.client.HTTPException, RuntimeError, ValueError) as error:
            detail = str(error)[:180]
            if frame.get("action") == "send":
                detail += " | Check receipt or history before sending again."
            respond(seq, "reply", detail=detail)
            continue
        detail = "ok" if result.get("cancelled") is not False else "cancel not confirmed"
        pending = (seq, board_records(result), detail)
        advance()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial_port")
    args = parser.parse_args()
    token = os.environ.get("MAGEAI_DEVICE_TOKEN")
    workstation = None
    if token:
        if not re.fullmatch(r"[0-9a-f]{64}", token):
            parser.error("Invalid MAGEAI_DEVICE_TOKEN.")
        workstation = Workstation(int(os.environ.get("MAGEAI_DEVICE_PORT", 6772)), token)
    try:
        with serial.Serial(port=None, baudrate=115200, timeout=1, write_timeout=3) as port:
            port.port = args.serial_port
            port.dtr = port.rts = False
            port.open()
            lock = threading.Lock()
            stopped = threading.Event()

            def send(data):
                with lock:
                    port.write(data)

            def terminal_input():
                try:
                    for line in sys.stdin:
                        send(line.encode("utf-8"))
                except serial.SerialException:
                    print("Serial link disconnected.", file=sys.stderr)
                finally:
                    stopped.set()

            print("Commands: info | ping | mic-test | list | open <id> | history | draft <text> | confirm | discard | cancel | receipt [id] | link-reset", flush=True)
            send(b"info\n")
            threading.Thread(target=terminal_input, daemon=True).start()
            service_board(port, send, workstation, stopped)
    except KeyboardInterrupt:
        pass
    except serial.SerialException as error:
        parser.exit(1, f"Serial link unavailable: {error}\n")


if __name__ == "__main__":
    main()
