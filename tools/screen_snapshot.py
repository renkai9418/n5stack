#!/usr/bin/env python3
"""Save the device's active LVGL screen over its USB serial console."""

import argparse
import base64
from collections import deque
from contextlib import suppress
import json
import secrets
import struct
import time
import zlib
from pathlib import Path

import serial

WIDTH = 320
HEIGHT = 480
BYTE_COUNT = WIDTH * HEIGHT * 2
CHUNKS_PER_BATCH = 20
PREFIX = b"@mageai "
DECODER = json.JSONDecoder()


def read_frame(port, buffer, deadline):
    while time.monotonic() < deadline:
        while b"\n" in buffer:
            line, _, rest = buffer.partition(b"\n")
            buffer[:] = rest
            start = line.rfind(PREFIX)
            if start == -1:
                continue
            try:
                frame, _ = DECODER.raw_decode(line[start + len(PREFIX):].decode())
                return frame
            except ValueError:
                continue
        buffer.extend(port.read(port.in_waiting or 1))
    return None


def unpack_pixels(packed, byte_count=BYTE_COUNT):
    pixels = bytearray()
    cursor = 0
    while cursor < len(packed):
        control = packed[cursor]
        cursor += 1
        count = (control & 127) + 1
        repeat = bool(control & 128)
        length = 2 if repeat else count * 2
        block = packed[cursor:cursor + length]
        if len(block) != length:
            raise RuntimeError("Invalid packed screen data")
        pixels.extend(block * count if repeat else block)
        cursor += length
        if len(pixels) > byte_count:
            raise RuntimeError("Screen data exceeds expected size")
    if len(pixels) != byte_count:
        raise RuntimeError("Incomplete screen data")
    return pixels


def read_snapshot(port, timeout=55):
    snapshot = secrets.randbelow(2**31 - 1) + 1
    deadline = time.monotonic() + timeout
    buffer = bytearray()
    header = None
    try:
        while header is None and time.monotonic() < deadline:
            port.write(f"screen-snapshot {snapshot}\n".encode())
            reply_until = min(deadline, time.monotonic() + 1.5)
            while (frame := read_frame(port, buffer, reply_until)) is not None:
                if frame.get("status") in ("snapshot-failed", "snapshot-busy"):
                    raise RuntimeError("The device could not capture the screen")
                if frame.get("type") == "screen-snapshot" and frame.get("snapshot") == snapshot:
                    header = frame
                    break
        if header is None:
            raise TimeoutError("No matching device snapshot")
        width = header.get("width", WIDTH)
        height = header.get("height", HEIGHT)
        if not isinstance(width, int) or not isinstance(height, int) or width < 1 or height < 1:
            raise RuntimeError("Invalid device screen dimensions")
        byte_count = width * height * 2
        if byte_count > BYTE_COUNT or header.get("bytes") != byte_count:
            raise RuntimeError("Invalid device screen byte count")
        chunk_size = header["chunk"]
        if not isinstance(chunk_size, int) or not 1 <= chunk_size <= 1024:
            raise RuntimeError("Invalid device chunk size")
        transfer_size = header.get("packed", byte_count)
        if not isinstance(transfer_size, int) or not 0 < transfer_size <= byte_count + byte_count // 256 + 1:
            raise RuntimeError("Invalid screen transfer size")
        missing = set(range(0, transfer_size, chunk_size))
        batches = deque(range(0, transfer_size, CHUNKS_PER_BATCH * chunk_size))
        pixels = bytearray(transfer_size)
        while missing and time.monotonic() < deadline:
            if batches:
                start = batches.popleft()
            else:
                start = max(0, min(missing) - 2 * chunk_size)
            end = min(start + chunk_size * CHUNKS_PER_BATCH, transfer_size)
            batch_offsets = set(range(start, end, chunk_size))
            if missing.isdisjoint(batch_offsets):
                continue
            port.write(f"screen-pixels {snapshot} {start}\n".encode())
            reply_until = min(deadline, time.monotonic() + 0.65)
            while (frame := read_frame(port, buffer, reply_until)) is not None:
                if frame.get("snapshot") != snapshot:
                    continue
                if frame.get("type") == "screen-batch" and frame.get("start") == start:
                    break
                if frame.get("type") != "screen-pixels" or frame.get("offset") not in missing:
                    continue
                offset = frame["offset"]
                try:
                    data = base64.b64decode(frame["data"], validate=True)
                except (ValueError, KeyError):
                    continue
                if len(data) != min(chunk_size, transfer_size - offset):
                    continue
                pixels[offset:offset + len(data)] = data
                missing.remove(offset)
                if missing.isdisjoint(batch_offsets):
                    break
        if missing:
            raise TimeoutError(f"Missing {len(missing)} chunks of the captured screen")
        return (unpack_pixels(pixels, byte_count) if "packed" in header else pixels), width, height
    finally:
        with suppress(serial.SerialException):
            port.write(f"screen-release {snapshot}\n".encode())


def write_png(path, pixels, width=WIDTH, height=HEIGHT):
    image = bytearray()
    for y in range(height):
        image.append(0)
        row = pixels[y * width * 2:(y + 1) * width * 2]
        for (pixel,) in struct.iter_unpack("<H", row):
            image.extend(((pixel >> 11) * 255 // 31, ((pixel >> 5) & 63) * 255 // 63, (pixel & 31) * 255 // 31))

    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    Path(path).write_bytes(
        b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
        chunk(b"IDAT", zlib.compress(image)) + chunk(b"IEND", b"")
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("output")
    args = parser.parse_args()
    with serial.Serial(port=None, baudrate=115200, timeout=0.15, write_timeout=3) as port:
        port.port = args.port
        port.dtr = port.rts = False
        port.open()
        write_png(args.output, *read_snapshot(port))


if __name__ == "__main__":
    main()
