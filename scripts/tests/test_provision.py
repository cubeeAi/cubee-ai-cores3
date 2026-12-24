"""用内存设备验证 USB 工具的写入范围和拒绝覆盖行为。"""
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import Mock

SPEC = importlib.util.spec_from_file_location(
    "provision", Path(__file__).resolve().parents[1] / "provision_cubee_device.py")
p = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(p)


class ProvisionTest(unittest.TestCase):
    def setUp(self):
        self.tool = Mock()
        self.chip = Mock(CHIP_NAME="ESP32-S3")
        self.table = struct.pack("<HBBII16sI", 0x50AA, 1, 2, p.OFFSET, p.SIZE,
                                 b"factory_nvs", 2)
        self.table += struct.pack("<HBBII16sI", 0x50AA, 1, 0x82, 0x800000, 0x40000,
                                  b"model", 0)
        self.blank = b"\xff" * p.SIZE
        self.image = b"T" * p.SIZE

    def test_write_once(self):
        self.tool.read_flash.side_effect = [self.table, self.blank, self.image]
        p.install(self.tool, self.chip, self.image)
        self.tool.write_flash.assert_called_once_with(self.tool.run_stub.return_value,
                                                      [(p.OFFSET, self.image)])
        self.tool.reset_chip.assert_called_once()

    def test_reject_nonempty_or_wrong_layout(self):
        for table, previous in ((self.table, self.image), (self.blank, self.blank)):
            self.tool.read_flash.side_effect = [table, previous]
            with self.assertRaises(ValueError):
                p.install(self.tool, self.chip, self.image)
            self.tool.write_flash.assert_not_called()

    def test_readback_failure(self):
        self.tool.read_flash.side_effect = [self.table, self.blank, self.blank]
        with self.assertRaises(ValueError):
            p.install(self.tool, self.chip, self.image)
        self.tool.reset_chip.assert_not_called()

    def test_invalid_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "input.json"
            for product, device in (("wrong", "test"), (p.PRODUCT, "invalid/id")):
                path.write_text(json.dumps(dict(productKey=product, deviceId=device, secret="demo")))
                path.chmod(0o600)
                with self.assertRaises(ValueError):
                    p.make_image(path)
