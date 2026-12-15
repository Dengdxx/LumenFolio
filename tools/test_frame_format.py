"""验证 Python 产帧与固件共用的 EPD1／EPD2 布局。"""

import struct
import unittest
from unittest.mock import patch
import zlib
from pathlib import Path

import make_schematic_frame as frame


class FrameFormatTests(unittest.TestCase):
    def test_six_inks_round_trip(self):
        for ink in frame.PREVIEW_RGB:
            with self.subTest(ink=ink):
                encoded = frame.pack([[ink] * frame.WIDTH] * frame.HEIGHT)
                magic, x, y, width, height, length = struct.unpack("<4s4HI", encoded[:16])
                self.assertEqual((magic, x, y, width, height), (b"EPD2", 0, 0, 1200, 1600))
                self.assertEqual(length, len(encoded) - 16)
                self.assertLess(len(encoded), 960012)
                self.assertEqual(zlib.decompress(encoded[16:]), bytes([ink * 17]) * 960000)

    def test_nibble_order_is_unchanged(self):
        row = [frame.BLACK, frame.WHITE, frame.YELLOW, frame.RED, frame.BLUE, frame.GREEN] * 200
        encoded = frame.pack([row] * frame.HEIGHT)
        self.assertEqual(zlib.decompress(encoded[16:]), b"\x01\x23\x56" * 320000)

    def test_raw_fallback(self):
        with patch.object(frame.zlib, "compress", return_value=b"x" * 960000):
            encoded = frame.pack([[frame.WHITE] * frame.WIDTH] * frame.HEIGHT)
        self.assertEqual(encoded[:4], b"EPD1")
        self.assertEqual(len(encoded), 960012)
        self.assertEqual(encoded[12:], b"\x11" * 960000)

    def test_wrong_dimensions_are_rejected(self):
        for rows in ([], [[0]], [[0] * frame.WIDTH] * (frame.HEIGHT - 1),
                     [[0] * frame.WIDTH] * (frame.HEIGHT - 1) + [[0]]):
            with self.subTest(rows=len(rows)):
                with self.assertRaises(SystemExit):
                    frame.pack(rows)

    def test_factory_reset_frame_asset_is_branded_sample(self):
        root = Path(__file__).resolve().parents[1] / "main"
        blob = (root / "factory_reset_frame.bin").read_bytes()
        boot = (root / "boot_frame.bin").read_bytes()
        magic, x, y, width, height, length = struct.unpack("<4s4HI", blob[:16])
        self.assertEqual((magic, x, y, width, height), (b"EPD2", 0, 0, 1200, 1600))
        self.assertEqual(length, len(blob) - 16)
        payload = zlib.decompress(blob[16:])
        self.assertEqual(len(payload), 960000)
        boot_magic = boot[:4]
        if boot_magic == b"EPD2":
            boot_length = struct.unpack("<I", boot[12:16])[0]
            boot_payload = zlib.decompress(boot[16:16 + boot_length])
        else:
            self.assertEqual(boot_magic, b"EPD1")
            boot_payload = boot[12:]
        self.assertEqual(len(boot_payload), len(payload))
        row_bytes = frame.WIDTH // 2
        changed = 0
        for row in range(frame.HEIGHT):
            start = row * row_bytes
            actual = payload[start:start + row_bytes]
            original = boot_payload[start:start + row_bytes]
            if 1508 <= row < 1585:
                self.assertEqual(actual[:215], original[:215])
                self.assertEqual(actual[385:], original[385:])
                changed += sum(left != right for left, right in zip(actual[215:385], original[215:385]))
            else:
                self.assertEqual(actual, original)
        self.assertGreater(changed, 1000, "the logo badge must be encoded in the frame payload")
        self.assertNotEqual(blob, boot)


if __name__ == "__main__":
    unittest.main()
