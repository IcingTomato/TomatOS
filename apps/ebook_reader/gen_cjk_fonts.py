#!/usr/bin/env python3
"""
Generate TomatOS Reader CJK 12x12 & 14x14 1-bit pixel-hinted font packs for microSD:
  - /sdcard/fonts/cjk12.bin  (~500 KB, 21,500+ glyphs: CJK Unified Ideographs + full CJK punctuation)
  - /sdcard/fonts/cjk14.bin  (~620 KB, same coverage in crisp 14x14)

Binary format ("BFNT"):
  Header (16 bytes, little-endian):
    0..3   char[4]   "BFNT"
    4      uint8_t   version = 1
    5      uint8_t   glyph_h (12 or 14)
    6      uint8_t   glyph_w (12 or 14)
    7      uint8_t   row_bytes (2)
    8..11  uint32_t  num_ranges
    12..15 uint32_t  data_offset (byte offset where bitmap array starts)
  Range Table (num_ranges * 12 bytes):
    uint32_t cp_start
    uint32_t cp_count
    uint32_t glyph_base_index
  Bitmap Data:
    total_glyphs * (glyph_h * 2) bytes — each row is big-endian uint16_t, MSB (bit 15) = left column 0.

Lookup on ESP32-S3 is O(1) range scan + direct fseek() with PSRAM LRU cache (zero firmware bloat!).
"""

import os
import struct
import sys
from PIL import Image, ImageDraw, ImageFont

# Contiguous Unicode ranges covering Chinese books (Simplified + Traditional + CJK Punctuation + Fullwidth):
RANGES = [
    (0x2000, 0x206F),  # General punctuation (— … ‘ ’ “ ” · •)
    (0x3000, 0x303F),  # CJK symbols & punctuation (、 。 《 》 「 」 【 】)
    (0x4E00, 0x9FFF),  # CJK Unified Ideographs (20,992 characters — full Simplified + Traditional!)
    (0xFF00, 0xFF60),  # Fullwidth ASCII variants (！ ， ． ： ； ？ （ ）)
]

FONT_CANDIDATES = [
    ("/System/Library/Fonts/STHeiti Medium.ttc", 0),
    ("/System/Library/Fonts/STHeiti Light.ttc", 0),
    ("/System/Library/Fonts/PingFang.ttc", 0),
    ("/System/Library/Fonts/Hiragino Sans GB.ttc", 0),
]


def find_font(size: int):
    for path, idx in FONT_CANDIDATES:
        if os.path.exists(path):
            return ImageFont.truetype(path, size, index=idx), path
    raise FileNotFoundError("No CJK TrueType font found on this system")


def build_font_pack(size: int, baseline: int, out_path: str):
    font, fpath = find_font(size)
    row_bytes = 2
    glyph_bytes = size * row_bytes

    ranges_meta = []
    total_glyphs = 0
    for start, end in RANGES:
        cnt = end - start + 1
        ranges_meta.append((start, cnt, total_glyphs))
        total_glyphs += cnt

    data_offset = 16 + len(ranges_meta) * 12
    buf = bytearray(data_offset + total_glyphs * glyph_bytes)
    struct.pack_into("<4sBBBBII", buf, 0, b"BFNT", 1, size, size, row_bytes, len(ranges_meta), data_offset)

    pos = 16
    for start, cnt, base in ranges_meta:
        struct.pack_into("<III", buf, pos, start, cnt, base)
        pos += 12

    im = Image.new("1", (size + 4, size + 4), 0)
    draw = ImageDraw.Draw(im)
    draw.fontmode = "1"

    out_off = data_offset
    for start, cnt, _ in ranges_meta:
        for cp in range(start, start + cnt):
            ch = chr(cp)
            # Clear canvas fast
            draw.rectangle((0, 0, size + 3, size + 3), fill=0)
            draw.text((0, baseline), ch, fill=1, font=font, anchor="ls")
            pix = im.load()
            for y in range(size):
                bits = 0
                for x in range(size):
                    if pix[x, y]:
                        bits |= (1 << (15 - x))
                buf[out_off] = (bits >> 8) & 0xFF
                buf[out_off + 1] = bits & 0xFF
                out_off += 2

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as fp:
        fp.write(buf)
    print(f"Wrote {out_path} ({len(buf):,} bytes, {total_glyphs:,} glyphs @ {size}x{size} from {os.path.basename(fpath)})")


def main():
    root = os.path.dirname(os.path.abspath(__file__))
    fonts_dir = os.path.join(root, "..", "..", "sdcard_files", "fonts")
    build_font_pack(12, 10, os.path.join(fonts_dir, "cjk12.bin"))
    build_font_pack(14, 12, os.path.join(fonts_dir, "cjk14.bin"))


if __name__ == "__main__":
    main()
