"""Package an ESP-IDF build into a signed MageAI OTA and USB release directory."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import load_pem_private_key

SLOT_BYTES = 7 * 1024 * 1024
BOARD_OFFSET = 24 + 8 + 256  # Image header, first segment header, esp_app_desc_t.
BOARD_BYTES = 32
USB_LAYOUT = {
    0x0: "bootloader.bin",
    0x8000: "partition-table.bin",
    0x10000: "app.bin",
    0xE10000: "ota_data_initial.bin",
}
ROOT = Path(__file__).resolve().parents[1]


def read_build(build, idf):
    config = (build / "sdkconfig").read_text(encoding="utf-8-sig")
    board_flags = [
        board for flag, board in (("MAGEAI_ES3C40P", "es3c40p"), ("MAGEAI_YIXING_Y2", "yixing-y2"))
        if f"CONFIG_{flag}=y" in config.splitlines()
    ]
    if len(board_flags) != 1 or any(flag not in config.splitlines() for flag in (
        'CONFIG_ESPTOOLPY_FLASHSIZE="16MB"',
        'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.ota.csv"',
        "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y",
        "CONFIG_MAGEAI_OTA_UPDATES=y",
    )):
        raise ValueError("Use a 16 MB OTA build for exactly one MageAI board")
    build_args = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    segments = {int(address, 0): file for address, file in build_args["flash_files"].items()}
    if segments.keys() != USB_LAYOUT.keys():
        raise ValueError("Unexpected USB flash address map")
    files = {USB_LAYOUT[address]: (build / file).read_bytes() for address, file in segments.items()}
    app = files["app.bin"]
    if (len(app) < BOARD_OFFSET + BOARD_BYTES or app[0] != 0xE9
            or struct.unpack_from("<I", app, 32)[0] != 0xABCD5432
            or app[80:112].split(b"\0", 1)[0] != b"mageai_devboard"):
        raise ValueError("Invalid ESP-IDF application image")
    descriptor = f"MAGEAI-BOARD:v1:{board_flags[0]}".encode("ascii").ljust(BOARD_BYTES, b"\0")
    if app[BOARD_OFFSET:BOARD_OFFSET + BOARD_BYTES] != descriptor:
        raise ValueError("Application board descriptor is missing or does not match sdkconfig")
    version = app[48:80].split(b"\0", 1)[0].decode("ascii")
    if not re.fullmatch(r"(?:0|[1-9][0-9]{0,2})(?:\.(?:0|[1-9][0-9]{0,2})){2}", version):
        raise ValueError("Use a release version such as 1.0.0")
    if len(app) > SLOT_BYTES:
        raise ValueError("Application exceeds 7 MiB OTA slot")
    if len(app) > 6.5 * 1024 * 1024:
        print("Firmware is over 6.5 MiB. Review flash headroom.", file=sys.stderr)

    tool = idf / "components" / "partition_table" / "gen_esp32part.py"
    def partition(name):
        return subprocess.check_output([sys.executable, str(tool), "--quiet",
                                      str(ROOT / name)])
    legacy = partition("partitions.es3c40p.csv")
    development = partition("partitions.display.csv")
    target = partition("partitions.ota.csv")
    if files["partition-table.bin"] != target or len(legacy) != len(target) or len(development) != len(target):
        raise ValueError("Built partition table does not match the migration layout")
    if not 0 < len(files["bootloader.bin"]) <= 0x8000:
        raise ValueError("Bootloader overlaps the partition table")
    if files["ota_data_initial.bin"] != b"\xff" * 0x2000:
        raise ValueError("OTA data initializer should select the first application")
    return board_flags[0], version, files, (legacy, target, development)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--key", type=Path, required=True)
    parser.add_argument("--idf", type=Path, required=True)
    args = parser.parse_args()
    board, version, files, tables = read_build(args.build, args.idf)
    key = load_pem_private_key(args.key.read_bytes(), password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise ValueError("An Ed25519 release signing key is required")
    prefix = f"/v1/firmware/{board}/{version}"
    segments = [
        {"path": f"{prefix}/{file}", "bytes": len(files[file]),
         "sha256": sha256(files[file]).hexdigest(), "offset": address}
        for address, file in USB_LAYOUT.items()
    ]
    payload = json.dumps({
        "schema": 1, "board": board, "version": version,
        "app": next(file for file in segments if file["offset"] == 0x10000),
        "usb": {
            "flashBytes": 16 * 1024 * 1024, "partitionBytes": len(tables[0]),
            "knownTables": [sha256(table).hexdigest() for table in tables],
            "segments": segments,
        },
    }, ensure_ascii=True, separators=(",", ":"))
    release = {"manifest": payload, "signature": key.sign(payload.encode("ascii")).hex()}
    destination = args.output / board / version
    destination.mkdir(parents=True)
    for name, data in files.items():
        (destination / name).write_bytes(data)
    (destination / "release.json").write_text(json.dumps(release) + "\n", encoding="ascii")
    print(f"Signed {board} {version} at {destination}")


if __name__ == "__main__":
    main()
