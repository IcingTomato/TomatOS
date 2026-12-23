#!/usr/bin/env python3
"""
Generate TomatOS Reader handcrafted pixel-perfect CJK bitmap font packs for microSD:
  - /sdcard/fonts/cjk10.bin  (~447 KB, 10x10 Fusion Pixel 10px — 6 lines x 23 Hanzi, Simp + Trad!)
  - /sdcard/fonts/cjk12.bin  (~536 KB, 12x12 Zpix v3.3.0 handcrafted pixel font — zero blobbing!)
  - /sdcard/fonts/cjk16.bin  (~715 KB, 16x16 GB18030 Bitmap Songti — unclipped baseline=16!)

Binary format ("BFNT"):
  Header (16 bytes, little-endian):
    0..3   char[4]   "BFNT"
    4      uint8_t   version = 1
    5      uint8_t   glyph_h (10, 12, or 16)
    6      uint8_t   glyph_w (10, 12, or 16)
    7      uint8_t   row_bytes (2)
    8..11  uint32_t  num_ranges
    12..15 uint32_t  data_offset (byte offset where bitmap array starts)
  Range Table (num_ranges * 12 bytes):
    uint32_t cp_start, uint32_t cp_count, uint32_t glyph_base_index
  Bitmap Data:
    total_glyphs * (glyph_h * 2) bytes — each row is big-endian uint16_t, MSB (bit 15) = column 0.
"""

import io
import json
import os
import struct
import tarfile
import urllib.request
import zlib
from PIL import Image, ImageDraw, ImageFont

RANGES = [
    (0x00A0, 0x00FF),  # Latin-1 Supplement (· × ÷ ± ° © ® é è ü ö ñ)
    (0x0391, 0x03C9),  # Greek letters (Α..Ω α..ω)
    (0x2000, 0x206F),  # General punctuation (— … ‘ ’ “ ” • ′ ″)
    (0x2190, 0x2199),  # Arrows (← ↑ → ↓ ↔ ↕)
    (0x2200, 0x22FF),  # Math operators (− ∞ ∈ ∑ √ ≈ ≠ ≤ ≥ ∧ ∨ ∪ ∩ ⊕ ≡ ∶)
    (0x2460, 0x2473),  # Circled numbers (①..⑳)
    (0x2500, 0x25CF),  # Box drawing + geometric shapes (─ │ □ ○ ● ▸)
    (0x3000, 0x303F),  # CJK symbols & punctuation (、 。 《 》 「 」 『 』)
    (0x3040, 0x30FF),  # Hiragana & Katakana
    (0x4E00, 0x9FFF),  # CJK Unified Ideographs (20,992 Simplified + Traditional Hanzi)
    (0xFE10, 0xFE6F),  # CJK vertical & small presentation forms
    (0xFF00, 0xFFEF),  # Fullwidth ASCII & currency (！ ， ： ； （ ） ￥)
]

BLANK_CPS = {
    0x00A0, 0x00AD, 0x3000,
    *range(0x2000, 0x2010),
    *range(0x2028, 0x2030),
    0x205F, 0x2060,
}

ZPIX_URL = "https://github.com/SolidZORO/zpix-pixel-font/releases/download/v3.3.0/zpix.bdf"
NPM_REGISTRY = os.environ.get("TOMATOS_NPM_REGISTRY", "https://registry.npmmirror.com")
NISC18030_PATH = "/System/Library/Fonts/Supplemental/NISC18030.ttf"
FALLBACK_CJK_FONTS = [
    ("/System/Library/Fonts/STHeiti Light.ttc", 0),
    ("/System/Library/Fonts/Supplemental/Arial Unicode.ttf", 0),
    ("/System/Library/Fonts/Supplemental/Songti.ttc", 3),
    ("/System/Library/Fonts/Hiragino Sans GB.ttc", 0),
]


def woff_to_sfnt(woff_bytes: bytes) -> bytes:
    sig, flavor, length, num_tables, reserved, total_sfnt, maj, min_, mo, ml, mol, po, pl = struct.unpack_from(
        ">4s4sIHHIIHHIIII", woff_bytes, 0
    )
    if sig != b"wOFF":
        raise ValueError(f"Expected WOFF signature, got {sig!r}")
    entries = []
    for i in range(num_tables):
        tag, offset, comp_len, orig_len, orig_csum = struct.unpack_from(">4sIIII", woff_bytes, 44 + i * 20)
        raw = woff_bytes[offset:offset + comp_len]
        tbl = zlib.decompress(raw) if comp_len < orig_len else raw
        entries.append((tag, orig_csum, tbl))
    entry_sel = 0
    while (1 << (entry_sel + 1)) <= num_tables:
        entry_sel += 1
    search_range = (1 << entry_sel) * 16
    range_shift = num_tables * 16 - search_range
    out = bytearray(struct.pack(">4sHHHH", flavor, num_tables, search_range, entry_sel, range_shift))
    table_off = 12 + num_tables * 16
    blobs = bytearray()
    for tag, csum, tbl in entries:
        out += struct.pack(">4sIII", tag, csum, table_off + len(blobs), len(tbl))
        blobs += tbl
        while len(blobs) % 4 != 0:
            blobs.append(0)
    out += blobs
    return bytes(out)


def ensure_fontsource_ttf(pkg_name: str, out_ttf: str) -> str:
    if os.path.exists(out_ttf):
        return out_ttf
    os.makedirs(os.path.dirname(out_ttf), exist_ok=True)
    meta = json.loads(urllib.request.urlopen(f"{NPM_REGISTRY}/{pkg_name}/latest", timeout=20).read().decode())
    tb_data = urllib.request.urlopen(meta["dist"]["tarball"], timeout=60).read()
    with tarfile.open(fileobj=io.BytesIO(tb_data), mode="r:gz") as tf:
        woff_member = next(m for m in tf.getmembers() if m.name.endswith(".woff"))
        woff_bytes = tf.extractfile(woff_member).read()
    with open(out_ttf, "wb") as fp:
        fp.write(woff_to_sfnt(woff_bytes))
    print(f"Cached {pkg_name} -> {out_ttf} ({os.path.getsize(out_ttf):,} bytes)")
    return out_ttf


def sfnt_cmap_cps(font_path: str) -> set:
    with open(font_path, "rb") as f:
        data = f.read()
    nt = struct.unpack_from(">H", data, 4)[0]
    coff = None
    for i in range(nt):
        tag, _, off, _ = struct.unpack_from(">4sIII", data, 12 + i * 16)
        if tag == b"cmap":
            coff = off
            break
    if coff is None:
        return set()
    ns = struct.unpack_from(">H", data, coff + 2)[0]
    cps = set()
    for i in range(ns):
        _, _, so = struct.unpack_from(">HHI", data, coff + 4 + i * 8)
        o = coff + so
        fmt = struct.unpack_from(">H", data, o)[0]
        if fmt == 4:
            sc = struct.unpack_from(">H", data, o + 6)[0] // 2
            ec = struct.unpack_from(f">{sc}H", data, o + 14)
            st = struct.unpack_from(f">{sc}H", data, o + 16 + sc * 2)
            for s, e in zip(st, ec):
                if s != 0xFFFF:
                    cps.update(range(s, e + 1))
        elif fmt == 12:
            ng = struct.unpack_from(">I", data, o + 12)[0]
            for g in range(ng):
                s, e, _ = struct.unpack_from(">III", data, o + 16 + g * 12)
                cps.update(range(s, e + 1))
    return cps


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
                    if bh > 0 and top_y >= cell_h:
                        top_y = cell_h - bh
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


def load_fallback_ttfs(size: int, baseline: int):
    loaded = []
    for p, idx in FALLBACK_CJK_FONTS:
        if os.path.exists(p):
            f = ImageFont.truetype(p, size, index=idx)
            loaded.append((f, render_ttf_glyph(f, "\uFFFF", size, baseline, clamp=False)))
    if not loaded:
        raise FileNotFoundError("No fallback CJK TTF font found")
    return loaded


def render_ttf_glyph(font, ch: str, size: int, baseline: int, x_off: int = 0, clamp: bool = True):
    """Render a 1-bit glyph onto a padded canvas and auto-clamp vertical bounds so top/bottom never clip."""
    pad = 6
    cw = size + pad * 2
    ch_h = size + pad * 2
    im = Image.new("1", (cw, ch_h), 0)
    d = ImageDraw.Draw(im)
    d.fontmode = "1"
    d.text((pad + x_off, pad + baseline), ch, fill=1, font=font, anchor="ls")

    src_y0 = pad
    if clamp:
        bb = im.getbbox()
        if bb is not None:
            _, iy0, _, iy1 = bb
            if iy0 < pad:
                src_y0 = iy0
            elif iy1 > pad + size:
                src_y0 = max(0, iy1 - size)

    pix = im.load()
    rows = []
    for y in range(size):
        sy = src_y0 + y
        bits = 0
        if 0 <= sy < ch_h:
            for x in range(size):
                sx = pad + x
                if 0 <= sx < cw and pix[sx, sy]:
                    bits |= (1 << (15 - x))
        rows.append(bits)
    return rows


def render_from_fallbacks(fallbacks, cp: int, size: int, baseline: int):
    ch = chr(cp)
    for f, notdef in fallbacks:
        raw = render_ttf_glyph(f, ch, size, baseline, clamp=False)
        if raw != notdef and any(raw):
            return render_ttf_glyph(f, ch, size, baseline, clamp=True)
    return [0] * size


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


def build_cjk10(cache_dir: str, out_path: str):
    f10_path = os.environ.get("FUSION10_TTF", os.path.join(cache_dir, "fusion10_sc.ttf"))
    f8_path = os.environ.get("FUSION8_TTF", os.path.join(cache_dir, "fusion8_sc.ttf"))
    ensure_fontsource_ttf("@fontsource/fusion-pixel-10px-monospaced-sc", f10_path)
    ensure_fontsource_ttf("@fontsource/fusion-pixel-8px-monospaced-sc", f8_path)

    c10 = sfnt_cmap_cps(f10_path)
    c8 = sfnt_cmap_cps(f8_path)
    f10 = ImageFont.truetype(f10_path, 10)
    f8 = ImageFont.truetype(f8_path, 8)
    fallbacks = load_fallback_ttfs(10, 8)
    hits10 = hits8 = 0

    def get_rows(cp: int):
        nonlocal hits10, hits8
        if cp in BLANK_CPS:
            return [0] * 10
        if cp in c10:
            rows = render_ttf_glyph(f10, chr(cp), 10, 8, clamp=True)
            if any(rows):
                hits10 += 1
                return rows
        if cp in c8:
            # Center handcrafted 8x8 pixel fallback neatly inside 9x9 ink box (x+1, baseline=7)
            rows = render_ttf_glyph(f8, chr(cp), 10, 7, x_off=1, clamp=True)
            if any(rows):
                hits8 += 1
                return rows
        return render_from_fallbacks(fallbacks, cp, 10, 8)

    write_bfnt(out_path, 10, get_rows)
    print(f"  -> Fusion10 hits: {hits10:,}, Fusion8 pixel fallback: {hits8:,}")


def build_cjk12(zpix_bdf: str, out_path: str):
    if not os.path.exists(zpix_bdf):
        print(f"Downloading Zpix v3.3.0 handcrafted 12x12 pixel BDF -> {zpix_bdf}...")
        os.makedirs(os.path.dirname(zpix_bdf), exist_ok=True)
        urllib.request.urlretrieve(ZPIX_URL, zpix_bdf)

    zpix = parse_bdf(zpix_bdf, cell_h=12)
    fallbacks = load_fallback_ttfs(12, 10)
    hits = 0

    def get_rows(cp: int):
        nonlocal hits
        if cp in BLANK_CPS:
            return [0] * 12
        g = zpix.get(cp)
        if g is not None and any(g):
            hits += 1
            return g
        return render_from_fallbacks(fallbacks, cp, 12, 10)

    write_bfnt(out_path, 12, get_rows)
    print(f"  -> Zpix handcrafted hits: {hits:,} (fallback for rare/math chars only)")


def build_cjk16(out_path: str):
    fallbacks = load_fallback_ttfs(16, 14)
    nisc = ImageFont.truetype(NISC18030_PATH, 16) if os.path.exists(NISC18030_PATH) else None
    # NISC18030.ttf is a true 16x16 bitmap strike whose ink spans y=[-16..-1] relative to baseline!
    # baseline=16 aligns all 20,902 Hanzi 1:1 into rows 0..15 with ZERO top or bottom clipping!
    notdef = render_ttf_glyph(nisc, "\uFFFF", 16, 16, clamp=False) if nisc else None
    hits = 0

    def get_rows(cp: int):
        nonlocal hits
        if cp in BLANK_CPS:
            return [0] * 16
        if nisc is not None and 0x4E00 <= cp <= 0x9FFF:
            rows = render_ttf_glyph(nisc, chr(cp), 16, 16, clamp=False)
            if rows != notdef and any(rows):
                hits += 1
                return rows
        return render_from_fallbacks(fallbacks, cp, 16, 14)

    write_bfnt(out_path, 16, get_rows)
    print(f"  -> GB18030 Bitmap 16x16 handcrafted hits (baseline=16, unclipped): {hits:,}")


def main():
    root = os.path.dirname(os.path.abspath(__file__))
    fonts_dir = os.path.join(root, "..", "..", "sdcard_files", "fonts")
    cache_dir = os.path.join(os.path.expanduser("~"), ".cache", "tomatos")
    zpix_cache = os.environ.get("ZPIX_BDF", os.path.join(cache_dir, "zpix.bdf"))

    build_cjk10(cache_dir, os.path.join(fonts_dir, "cjk10.bin"))
    build_cjk12(zpix_cache, os.path.join(fonts_dir, "cjk12.bin"))
    build_cjk16(os.path.join(fonts_dir, "cjk16.bin"))


if __name__ == "__main__":
    main()
