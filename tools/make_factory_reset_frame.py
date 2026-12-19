"""把内置样片与 LumenFolio 品牌标识合成恢复出厂单次画面。

输入为 ``main/boot_frame.bin`` 的中性样片，以及 ``assets/branding`` 中的图标和字标。
输出 ``main/factory_reset_frame.bin`` 并嵌入应用镜像，避免读取已移除的 artifacts 分区。
低电关机提示图 ``main/shutdown_frame.bin`` 不参与合成。
"""

from __future__ import annotations

import hashlib
import struct
import zlib
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

WIDTH = 1200
HEIGHT = 1600
ROW_BYTES = WIDTH // 2
CODES = (0x0, 0x1, 0x2, 0x3, 0x5, 0x6)
PREVIEW_RGB = (
    (0, 0, 0),
    (255, 255, 255),
    (255, 214, 0),
    (196, 0, 0),
    (0, 70, 210),
    (0, 150, 55),
)
PALETTE = np.asarray(PREVIEW_RGB, dtype=np.float32)
CODE_TABLE = np.asarray(CODES, dtype=np.uint8)


def decode_frame(path: Path) -> np.ndarray:
    blob = path.read_bytes()
    magic, x, y, width, height = struct.unpack("<4s4H", blob[:12])
    if (magic not in (b"EPD1", b"EPD2") or x or y or width != WIDTH or height != HEIGHT):
        raise SystemExit(f"{path} 不是 1200x1600 的 EPD1/EPD2 帧")
    if magic == b"EPD2":
        (length,) = struct.unpack("<I", blob[12:16])
        raw = zlib.decompress(blob[16:16 + length])
    else:
        raw = blob[12:]
    if len(raw) != HEIGHT * ROW_BYTES:
        raise SystemExit(f"{path} 像素长度错误：{len(raw)}")
    return np.frombuffer(raw, dtype=np.uint8).reshape(HEIGHT, ROW_BYTES).copy()


def unpack_nibbles(raw: np.ndarray) -> np.ndarray:
    pixels = np.empty((HEIGHT, WIDTH), dtype=np.uint8)
    pixels[:, 0::2] = raw >> 4
    pixels[:, 1::2] = raw & 0x0F
    return pixels


def pack_nibbles(pixels: np.ndarray) -> bytes:
    raw = np.empty((HEIGHT, ROW_BYTES), dtype=np.uint8)
    raw[:] = ((pixels[:, 0::2] & 0x0F) << 4) | (pixels[:, 1::2] & 0x0F)
    payload = raw.tobytes()
    dimensions = struct.pack("<HHHH", 0, 0, WIDTH, HEIGHT)
    compressed = zlib.compress(payload, level=6)
    if 16 + len(compressed) < 12 + len(payload):
        return b"EPD2" + dimensions + struct.pack("<I", len(compressed)) + compressed
    return b"EPD1" + dimensions + payload


def quantize(image: Image.Image) -> np.ndarray:
    rgb = np.asarray(image.convert("RGB"), dtype=np.float32)
    index = np.argmin(np.sum((rgb[..., None, :] - PALETTE) ** 2, axis=-1), axis=-1)
    return CODE_TABLE[index]


def rounded_mask(width: int, height: int, radius: int) -> np.ndarray:
    mask = Image.new("L", (width, height), 0)
    ImageDraw.Draw(mask).rounded_rectangle(
        (0, 0, width - 1, height - 1), radius=radius, fill=255
    )
    return np.asarray(mask) > 127


def compose(repo: Path) -> tuple[np.ndarray, bytes]:
    sample = unpack_nibbles(decode_frame(repo / "main" / "boot_frame.bin"))

    plate_box = (430, 1508, 770, 1585)
    plate_width = plate_box[2] - plate_box[0]
    plate_height = plate_box[3] - plate_box[1]
    plate = Image.new("RGB", (plate_width, plate_height), (255, 255, 255))
    icon = Image.open(repo / "assets" / "branding" / "lumen-folio-icon.png").convert("RGBA")
    wordmark = Image.open(repo / "assets" / "branding" / "lumen-folio-wordmark.png").convert("RGBA")
    icon = icon.resize((56, 56), Image.Resampling.LANCZOS)
    wordmark = wordmark.resize((200, round(wordmark.height * 200 / wordmark.width)), Image.Resampling.LANCZOS)

    gap = 14
    content_width = icon.width + gap + wordmark.width
    left = (plate_width - content_width) // 2
    plate.paste(icon, (left, (plate_height - icon.height) // 2), icon)
    plate.paste(wordmark, (left + icon.width + gap, (plate_height - wordmark.height) // 2), wordmark)

    plate_codes = quantize(plate)
    region = sample[plate_box[1]:plate_box[3], plate_box[0]:plate_box[2]]
    mask = rounded_mask(plate_width, plate_height, 14)
    region[mask] = plate_codes[mask]
    return sample, pack_nibbles(sample)


def preview(pixels: np.ndarray) -> Image.Image:
    lookup = np.zeros(16, dtype=np.int32)
    for index, code in enumerate(CODES):
        lookup[code] = index
    return Image.fromarray(np.asarray(PREVIEW_RGB, dtype=np.uint8)[lookup[pixels]])


def main() -> None:
    repo = Path(__file__).resolve().parents[1]
    pixels, blob = compose(repo)
    output = repo / "main" / "factory_reset_frame.bin"
    output.write_bytes(blob)
    preview_path = repo / ".cache" / "factory_reset_preview.png"
    preview_path.parent.mkdir(parents=True, exist_ok=True)
    preview(pixels).save(preview_path)
    print(output, len(blob), hashlib.sha256(blob).hexdigest().upper())
    print(preview_path)


if __name__ == "__main__":
    main()
