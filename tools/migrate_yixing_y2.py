"""验证义星 Y2 v1.0.23 发布包，并迁移已核对的供应商样板。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys

import esptool
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

from package_firmware import ROOT, SLOT_BYTES, USB_LAYOUT

FLASH_BYTES = 16 * 1024 * 1024
FACTORY_TABLE = "86e422d41a6d4e63ea3e41fcfda8832dd7d54ffe69b8101a4c263fca1ee6feff"
PREFIX = "/v1/firmware/yixing-y2/1.0.23/"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def release_images(directory):
    wrapper = json.loads((directory / "release.json").read_bytes())
    header = (ROOT / "main/mageai_ota_key.h").read_text()
    public_key = re.search(r'MAGEAI_OTA_PUBLIC_KEY "([a-f0-9]{64})"', header)
    if not public_key:
        raise ValueError("仓库中的 OTA 公钥格式无效")
    payload = wrapper["manifest"].encode("ascii")
    key = Ed25519PublicKey.from_public_bytes(bytes.fromhex(public_key[1]))
    key.verify(bytes.fromhex(wrapper["signature"]), payload)
    manifest = json.loads(payload)
    usb = manifest["usb"]
    if (manifest["schema"], manifest["board"], manifest["version"], usb["flashBytes"]) != (
        1, "yixing-y2", "1.0.23", FLASH_BYTES
    ):
        raise ValueError("发布清单与目标义星 Y2 v1.0.23 不符")

    images = {}
    for segment in usb["segments"]:
        offset = segment["offset"]
        name = USB_LAYOUT.get(offset)
        if not name or offset in images or segment["path"] != PREFIX + name:
            raise ValueError("发布清单含有非预期的写入地址或文件")
        data = (directory / name).read_bytes()
        if len(data) != segment["bytes"] or digest(data) != segment["sha256"]:
            raise ValueError(f"{name} 大小或 SHA-256 校验失败")
        images[offset] = data
    if images.keys() != USB_LAYOUT.keys():
        raise ValueError("发布包缺少 USB 镜像")
    app = images[0x10000]
    if len(app) > SLOT_BYTES or app[48:80].rstrip(b"\0") != b"1.0.23":
        raise ValueError("应用镜像版本或大小不符")
    # 原 otadata 位于新 NVS 的末尾，迁移时一并初始化。保留 phy_init。
    images[0x9000] = b"\xff" * 0x6000
    return sorted(images.items())


def check_factory_image(data):
    if len(data) != FLASH_BYTES or digest(data[0x8000:0x8c00]) != FACTORY_TABLE:
        raise ValueError("镜像长度或供应商原厂分区指纹不匹配")
    app = data[0x20000:0x470000]
    if (app[0] != 0xe9 or app[80:112].rstrip(b"\0") != b"xiaozhi"
            or b"yixing_Y2_2.4TFT\0" not in app):
        raise ValueError("原厂应用中未找到对应的小智 Y2 板型标识")


def backup_flash(esp, directory):
    directory.mkdir(mode=0o700, exist_ok=False)
    checksums = []
    for number in (1, 2):
        name = f"flash-read-{number}.bin"
        data = esptool.read_flash(esp, 0, FLASH_BYTES, no_progress=True)
        check_factory_image(data)
        path = directory / name
        with path.open("xb") as out:
            out.write(data)
            out.flush()
            os.fsync(out.fileno())
        checksum = digest(path.read_bytes())
        if checksum != digest(data):
            raise ValueError(f"{name} 本地回读校验失败")
        checksums.append(checksum)
    if checksums[0] != checksums[1]:
        raise ValueError("两次独立读取的 SHA-256 不一致，已停止迁移")
    with (directory / "SHA256SUMS.txt").open("x") as out:
        for number, checksum in enumerate(checksums, 1):
            out.write(f"{checksum}  flash-read-{number}.bin\n")
    print(f"两份备份已校验：{directory.resolve()}，SHA-256 {checksums[0]}", flush=True)


def migrate(args, images):
    mac = args.mac.lower().replace(":", "")
    if not re.fullmatch(r"[0-9a-f]{12}", mac):
        raise ValueError("请输入目标芯片的完整 MAC 地址")
    with esptool.detect_chip(args.port, connect_attempts=3) as rom:
        if rom.CHIP_NAME != "ESP32-S3" or bytes(rom.read_mac()).hex() != mac:
            raise ValueError("芯片型号或 MAC 与指定设备不符")
        if rom.get_secure_boot_enabled() or rom.get_flash_encryption_enabled():
            raise ValueError("该样板启用了安全启动或 Flash 加密")
        esp = rom.run_stub()
        esptool.attach_flash(esp)
        if ((esp.flash_id() >> 16) & 0xff) != 0x18:
            raise ValueError("Flash 容量与 16 MiB 不符")
        table = esptool.read_flash(esp, 0x8000, 0xc00, no_progress=True)
        if digest(table) != FACTORY_TABLE:
            raise ValueError("当前布局不适用此次迁移")
        backup_flash(esp, args.backup_dir)
        esptool.write_flash(esp, images, no_progress=True, erase_all=False)
        esptool.verify_flash(esp, images)
        esptool.reset_chip(esp)
        print("五个写入区域校验通过，设备已复位。请从启动日志核对运行版本。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    check = commands.add_parser("check", help="离线验证发布包，可同时核对原厂备份布局")
    check.add_argument("release", type=Path)
    check.add_argument("--factory-image", type=Path)
    flash = commands.add_parser("migrate", help="读取两份原厂备份，然后迁移指定设备")
    flash.add_argument("release", type=Path)
    flash.add_argument("--port", required=True)
    flash.add_argument("--mac", required=True)
    flash.add_argument("--backup-dir", required=True, type=Path)
    args = parser.parse_args()
    images = release_images(args.release)
    if args.command == "migrate":
        migrate(args, images)
    else:
        if args.factory_image:
            check_factory_image(args.factory_image.read_bytes())
        print("离线校验通过")


if __name__ == "__main__":
    try:
        main()
    except InvalidSignature:
        sys.exit("发布清单签名无效")
    except (OSError, ValueError, KeyError, esptool.FatalError) as error:
        sys.exit(f"操作已停止：{error}")
