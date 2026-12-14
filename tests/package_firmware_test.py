"""Check real OTA images and migration tables without loading a signing key."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from package_firmware import BOARD_BYTES, BOARD_OFFSET, read_build


def check_rejected(build, image, idf):
    with TemporaryDirectory() as name:
        temp = Path(name)
        (temp / "sdkconfig").write_bytes((build / "sdkconfig").read_bytes())
        layout = json.loads((build / "flasher_args.json").read_text())
        (temp / "wrong.bin").write_bytes(image)
        for address, filename in layout["flash_files"].items():
            layout["flash_files"][address] = "wrong.bin" if int(address, 0) == 0x10000 else str(build / filename)
        (temp / "flasher_args.json").write_text(json.dumps(layout))
        try:
            read_build(temp, idf)
        except ValueError as exc:
            assert "board descriptor" in str(exc), exc
        else:
            raise AssertionError("A mismatched or unmarked application was accepted")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("idf", type=Path)
    parser.add_argument("y2", type=Path)
    parser.add_argument("es", type=Path)
    parser.add_argument("development", type=Path, help="Non-OTA display board build")
    args = parser.parse_args()
    release = json.loads((ROOT / "tools/yixing-y2-v1.0.23-release.json").read_text())
    old = json.loads(release["manifest"])["usb"]["knownTables"]
    y2, es = args.y2.resolve(), args.es.resolve()
    first = read_build(y2, args.idf)
    second = read_build(es, args.idf)
    assert first[0] == "yixing-y2" and second[0] == "es3c40p" and first[1] == second[1]
    assert first[3] == second[3]
    assert [sha256(table).hexdigest() for table in first[3][:2]] == old
    assert first[3][2] == (args.development / "partition_table/partition-table.bin").read_bytes()
    assert len(set(first[3])) == 3
    check_rejected(y2, second[2]["app.bin"], args.idf)
    check_rejected(es, first[2]["app.bin"], args.idf)
    missing = bytearray(first[2]["app.bin"])
    missing[BOARD_OFFSET:BOARD_OFFSET + BOARD_BYTES] = bytes(BOARD_BYTES)
    check_rejected(y2, missing, args.idf)
    print("Both matching images passed. Both swapped images and the missing marker were rejected.")
    print("Verified legacy, OTA and development partition tables.")


if __name__ == "__main__":
    main()
