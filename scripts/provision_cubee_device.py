"""给已烧录 Cubee AI 固件的新 CoreS3 写入一次出厂身份。"""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tempfile

PRODUCT = "CUAIJHKHGYTH"
OFFSET = 0x10000
SIZE = 0x2000


def make_image(path):
    """复用平台导出的私有 JSON，按 SDK 的只读 NVS 格式生成镜像。"""
    if os.name == "posix" and stat.S_IMODE(path.stat().st_mode) & 0o077:
        raise ValueError("请用 chmod 600 限制凭据文件权限")
    obj = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(obj, dict) or obj.get("productKey") != PRODUCT:
        raise ValueError("产品与 CoreS3 不匹配")
    device, secret = obj.get("deviceId"), obj.get("secret")
    if not isinstance(device, str) or not re.fullmatch(r"[a-zA-Z0-9_-]{1,128}", device):
        raise ValueError("设备 ID 无效")
    if not isinstance(secret, str) or not re.fullmatch(r"[!-~]{1,256}", secret):
        raise ValueError("密钥格式无效")
    if any(field.startswith("REPLACE_WITH_") for field in (device, secret)):
        raise ValueError("请使用已分配的设备身份")
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        with (folder / "input.csv").open("w", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerows([
                ["key", "type", "encoding", "value"],
                ["factory_cfg", "namespace", "", ""],
                ["product_key", "data", "string", PRODUCT],
                ["mqtt_device_id", "data", "string", device],
                ["mqtt_secret", "data", "string", secret],
            ])
        # 生成器的错误可能带输入行，不直接转发到终端。
        subprocess.run([sys.executable, "-m", "esp_idf_nvs_partition_gen", "generate",
                        "input.csv", "identity.bin", hex(SIZE)], cwd=tmp,
                       capture_output=True, check=True)
        data = (folder / "identity.bin").read_bytes()
        if len(data) not in (4096, SIZE) or secret.encode() + b"\0" not in data:
            raise ValueError("出厂分区镜像生成异常")
        return data.ljust(SIZE, b"\xff")


def install(tool, chip, image):
    """同一 USB 连接内核对目标和空白状态，拒绝覆盖旧设备和不匹配的分区表。"""
    if chip.CHIP_NAME != "ESP32-S3" or len(image) != SIZE:
        raise ValueError("目标芯片或镜像大小不匹配")
    esp = tool.run_stub(chip)
    tool.attach_flash(esp)
    table = tool.read_flash(esp, 0x8000, 4096)
    entries = {}
    for magic, kind, sub, offset, size, name, flags in struct.iter_unpack("<HBBII16sI", table):
        if magic != 0x50AA:
            break
        entries[name.rstrip(b"\0")] = (kind, sub, offset, size, flags)
    if (entries.get(b"factory_nvs") != (1, 2, OFFSET, SIZE, 2)
            or entries.get(b"model") != (1, 0x82, 0x800000, 0x40000, 0)):
        raise ValueError("未找到本项目分区表，请先完整烧录固件")
    if tool.read_flash(esp, OFFSET, SIZE) != b"\xff" * SIZE:
        raise ValueError("出厂分区已有数据，已停止，未覆盖")
    tool.write_flash(esp, [(OFFSET, image)])
    if tool.read_flash(esp, OFFSET, SIZE) != image:
        raise ValueError("写入后读回不一致，请保留设备排查")
    tool.reset_chip(esp)


def main():
    """身份仅来自指定私有文件，不接收命令行明文密钥。"""
    import esptool
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--credentials", type=Path, required=True)
    args = parser.parse_args()
    try:
        image = make_image(args.credentials)
        with esptool.detect_chip(args.port) as chip:
            install(esptool, chip, image)
    except (OSError, json.JSONDecodeError, subprocess.CalledProcessError):
        parser.error("请检查私有 JSON 文件、ESP-IDF Python 环境和 USB 连接")
    except ValueError as exc:
        parser.error(str(exc))
    print("出厂身份已写入并读回确认，设备正在重启。")


if __name__ == "__main__":
    main()
