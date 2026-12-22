#!/usr/bin/env python3
"""
Generate TomatOS Reader handcrafted pixel-perfect CJK bitmap font packs for microSD:
  - /sdcard/fonts/cjk12.bin  (~498 KB, 12x12 Zpix v3.3.0 handcrafted pixel font — zero blobbing!)
  - /sdcard/fonts/cjk16.bin  (~664 KB, 16x16 GB18030 Bitmap handcrafted Songti — print-grade clarity!)

Binary format ("BFNT"):
  Header (16 bytes, little-endian):
    0..3   char[4]   "BFNT"
    4      uint8_t   version = 1
    5      uint8_t   glyph_h (12 or 16)
    6      uint8_t   glyph_w (12 or 16)
    7      uint8_t   row_bytes (2)
    8..11  uint32_t  num_ranges
    12..15 uint32_t  data_offset (byte offset where bitmap array starts)
  Range Table (num_ranges * 12 bytes):
    uint32_t cp_start, uint32_t cp_count, uint32_t glyph_base_index
  Bitmap Data:
    total_glyphs * (glyph_h * 2) bytes — each row is big-endian uint16_t, MSB (bit 15) = column 0.
"""

import os
import struct
import urllib.request
from PIL import Image, ImageDraw, ImageFont

RANGES = [
    (0x2000, 0x206F),  # General punctuation (— … ‘ ’ “ ” · •)
    (0x3000, 0x303F),  # CJK symbols & punctuation (、 。 《 》 「 」 【 】)
    (0x4E00, 0x9FFF),  # CJK Unified Ideographs (20,992 Simplified + Traditional Hanzi)
    (0xFF00, 0xFF60),  # Fullwidth ASCII variants (！ ， ． ： ； ？ （ ）)
]

ZPIX_URL = "https://github.com/SolidZORO/zpix-pixel-font/releases/download/v3.3.0/zpix.bdf"
NISC18030_PATH = "/System/Library/Fonts/Supplemental/NISC18030.ttf"
FALLBACK_CJK_FONTS = [
    ("/System/Library/Fonts/STHeiti Light.ttc", 0),
    ("/System/Library/Fonts/Supplemental/Songti.ttc", 3),
    ("/System/Library/Fonts/Hiragino Sans GB.ttc", 0),
]


def parse_bdf(path: str, cell_h: int = 12):
    glyphs = {}
    font_ascent = cell_h - 2
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        enc = None
        bbx = None
        in_bmp = False
        rows = []
        for line in f:
            line = line.strip()
            if line.startswith("FONT_ASCENT "):
                font_ascent = int(line.split()[1])
            elif line.startswith("ENCODING "):
                enc = int(line.split()[1])
            elif line.startswith("BBX "):
                parts = line.split()
                bbx = (int(parts[1]), int(parts[2]), int(parts[3]), int(parts[4]))
            elif line == "BITMAP":
                in_bmp = True
                rows = []
            elif line == "ENDCHAR":
                if enc is not None and bbx is not None and in_bmp:
                    bw, bh, bx, by = bbx
                    grid = [0] * cell_h
                    top_y = font_ascent - (by + bh)
                    for r_i, hex_s in enumerate(rows):
                        y = top_y + r_i
                        if 0 <= y < cell_h:
                            val = int(hex_s, 16)
                            n_bits = len(hex_s) * 4
                            shifted = (val << (16 - n_bits)) if n_bits <= 16 else (val >> (n_bits - 16))
                            if bx >= 0:
                                shifted >>= bx
                            else:
                                shifted = (shifted << (-bx)) & 0xFFFF
                            grid[y] |= (shifted & 0xFFFF)
                    glyphs[enc] = grid
                enc = None
                bbx = None
                in_bmp = False
                rows = []
            elif in_bmp:
                rows.append(line)
    return glyphs


def load_fallback_ttf(size: int):
    for p, idx in FALLBACK_CJK_FONTS:
        if os.path.exists(p):
            return ImageFont.truetype(p, size, index=idx)
    raise FileNotFoundError("No fallback CJK TTF font found")


def render_ttf_glyph(font, ch: str, size: int, baseline: int):
    im = Image.new("1", (size + 4, size + 4), 0)
    d = ImageDraw.Draw(im)
    d.fontmode = "1"
    d.text((0, baseline), ch, fill=1, font=font, anchor="ls")
    pix = im.load()
    rows = []
    for y in range(size):
        bits = 0
        for x in range(size):
            if pix[x, y]:
                bits |= (1 << (15 - x))
        rows.append(bits)
    return rows


def write_bfnt(out_path: str, size: int, get_rows_fn):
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

    out_off = data_offset
    for start, cnt, _ in ranges_meta:
        for cp in range(start, start + cnt):
            rows = get_rows_fn(cp)
            for y in range(size):
                bits = rows[y] if y < len(rows) else 0
                buf[out_off] = (bits >> 8) & 0xFF
                buf[out_off + 1] = bits & 0xFF
                out_off += 2

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as fp:
        fp.write(buf)
    print(f"Wrote {out_path} ({len(buf):,} bytes, {total_glyphs:,} glyphs @ {size}x{size})")


def build_cjk12(zpix_bdf: str, out_path: str):
    if not os.path.exists(zpix_bdf):
        print(f"Downloading Zpix v3.3.0 handcrafted 12x12 pixel BDF -> {zpix_bdf}...")
        os.makedirs(os.path.dirname(zpix_bdf), exist_ok=True)
        urllib.request.urlretrieve(ZPIX_URL, zpix_bdf)

    zpix = parse_bdf(zpix_bdf, cell_h=12)
    fb12 = load_fallback_ttf(12)
    hits = 0

    def get_rows(cp: int):
        nonlocal hits
        g = zpix.get(cp)
        if g is not None:
            hits += 1
            return g
        return render_ttf_glyph(fb12, chr(cp), 12, 10)

    write_bfnt(out_path, 12, get_rows)
    print(f"  -> Zpix handcrafted hits: {hits:,} (fallback for rare chars only)")


def build_cjk16(out_path: str):
    fb16 = load_fallback_ttf(16)
    nisc = ImageFont.truetype(NISC18030_PATH, 16) if os.path.exists(NISC18030_PATH) else None
    notdef = render_ttf_glyph(nisc, "\uFFFF", 16, 14) if nisc else None
    hits = 0

    def get_rows(cp: int):
        nonlocal hits
        if nisc is not None and 0x4E00 <= cp <= 0x9FFF:
            rows = render_ttf_glyph(nisc, chr(cp), 16, 14)
            if rows != notdef:
                hits += 1
                return rows
        return render_ttf_glyph(fb16, chr(cp), 16, 14)

    write_bfnt(out_path, 16, get_rows)
    print(f"  -> GB18030 Bitmap 16x16 handcrafted hits: {hits:,}")


def main():
    root = os.path.dirname(os.path.abspath(__file__))
    fonts_dir = os.path.join(root, "..", "..", "sdcard_files", "fonts")
    zpix_cache = os.environ.get(
        "ZPIX_BDF",
        os.path.join(os.path.expanduser("~"), ".cache", "tomatos", "zpix.bdf"),
    )
    build_cjk12(zpix_cache, os.path.join(fonts_dir, "cjk12.bin"))
    build_cjk16(os.path.join(fonts_dir, "cjk16.bin"))


if __name__ == "__main__":
    main()
