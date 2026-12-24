"""確認開發版包含 fm.ico 的全部十個尺寸。"""
import struct
import unittest

from main import EXE, ROOT


class Resources(unittest.TestCase):
    def test_embedded_icons(self):
        exe = EXE.read_bytes()
        icon = (ROOT / "app/assets/fm.ico").read_bytes()
        count = struct.unpack_from("<H", icon, 4)[0]
        self.assertEqual(count, 10)
        for i in range(count):
            size, offset = struct.unpack_from("<II", icon, 14 + 16 * i)
            self.assertGreater(size, 0)
            self.assertLessEqual(offset + size, len(icon))
            self.assertTrue(icon[offset:offset + size] in exe, f"缺少圖示 {i}")
