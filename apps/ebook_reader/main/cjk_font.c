#include "cjk_font.h"
#include "byok_bsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "cjk_font";

#define MAX_FONT_RANGES 16

typedef struct {
    uint32_t cp_start;
    uint32_t cp_count;
    uint32_t base_idx;
} bfnt_range_t;

typedef struct {
    bool         loaded;
    uint8_t      glyph_h;
    uint8_t      glyph_w;
    uint8_t      row_bytes;
    uint32_t     num_ranges;
    uint32_t     data_offset;
    bfnt_range_t ranges[MAX_FONT_RANGES];
    uint8_t     *ram_data;     // Full font bitmap table cached in PSRAM (O(1) instant lookup)
    size_t       ram_size;
    FILE        *sd_fp;        // Fallback file handle if PSRAM was tight
} bfnt_pack_t;

// Single-slot active PSRAM cache: keeps only 10px (~436 KB) OR 12px (~524 KB) OR 16px (~698 KB) resident,
// freeing +650-715 KB PSRAM for huge EPUB chapters!
static bfnt_pack_t s_pack;
static int         s_active_slot = 0; // 0=none, 10=cjk10, 12=cjk12, 16=cjk16/cjk14
static bool        s_has_10      = false;
static bool        s_has_12      = false;
static bool        s_has_16      = false;
static bool        s_has_14      = false;

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 16;
}

static void unload_pack(bfnt_pack_t *pk) {
    if (pk->ram_data) free(pk->ram_data);
    if (pk->sd_fp) fclose(pk->sd_fp);
    memset(pk, 0, sizeof(*pk));
}

static bool load_pack(bfnt_pack_t *pk, const char *path) {
    unload_pack(pk);
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGW(TAG, "Font pack not found: %s", path);
        return false;
    }

    uint8_t hdr[16];
    if (fread(hdr, 1, 16, f) != 16 || memcmp(hdr, "BFNT", 4) != 0 || hdr[4] != 1) {
        ESP_LOGW(TAG, "Invalid BFNT header: %s", path);
        fclose(f);
        return false;
    }

    pk->glyph_h     = hdr[5];
    pk->glyph_w     = hdr[6];
    pk->row_bytes   = hdr[7];
    pk->num_ranges  = rd_u32le(hdr + 8);
    pk->data_offset = rd_u32le(hdr + 12);
    if (pk->num_ranges > MAX_FONT_RANGES || pk->glyph_h < 8 || pk->glyph_h > 16 || pk->row_bytes != 2) {
        fclose(f);
        return false;
    }

    uint8_t rbuf[MAX_FONT_RANGES * 12];
    if (fread(rbuf, 12, pk->num_ranges, f) != pk->num_ranges) {
        fclose(f);
        return false;
    }
    for (uint32_t i = 0; i < pk->num_ranges; i++) {
        pk->ranges[i].cp_start = rd_u32le(rbuf + i * 12 + 0);
        pk->ranges[i].cp_count = rd_u32le(rbuf + i * 12 + 4);
        pk->ranges[i].base_idx = rd_u32le(rbuf + i * 12 + 8);
    }

    fseek(f, 0, SEEK_END);
    long total_sz = ftell(f);
    if (total_sz <= (long)pk->data_offset) {
        fclose(f);
        return false;
    }
    size_t data_sz = (size_t)(total_sz - (long)pk->data_offset);

    // Load entire bitmap table into 2 MB PSRAM so page flips are 100% RAM-speed (<1ms)
    uint8_t *mem = heap_caps_malloc(data_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem) {
        fseek(f, (long)pk->data_offset, SEEK_SET);
        if (fread(mem, 1, data_sz, f) == data_sz) {
            pk->ram_data = mem;
            pk->ram_size = data_sz;
            fclose(f);
            pk->loaded = true;
            ESP_LOGI(TAG, "Loaded %s into PSRAM (%u KB, %dx%d, %lu ranges)",
                     path, (unsigned)(data_sz / 1024), pk->glyph_w, pk->glyph_h,
                     (unsigned long)pk->num_ranges);
            return true;
        }
        free(mem);
    }

    // Fallback: keep FILE* open and fseek per glyph
    pk->sd_fp = f;
    pk->loaded = true;
    ESP_LOGI(TAG, "Opened %s in SD-stream mode (%dx%d)", path, pk->glyph_w, pk->glyph_h);
    return true;
}

static const bfnt_pack_t *ensure_slot(int slot) {
    if (slot != 10 && slot != 12 && slot != 16) return NULL;
    if (s_pack.loaded && s_active_slot == slot) return &s_pack;
    if (!byok_sd_is_mounted()) return NULL;

    unload_pack(&s_pack);
    s_active_slot = 0;

    bool ok = false;
    if (slot == 10 && s_has_10) {
        ok = load_pack(&s_pack, "/sdcard/fonts/cjk10.bin");
    } else if (slot == 12 && s_has_12) {
        ok = load_pack(&s_pack, "/sdcard/fonts/cjk12.bin");
    } else if (slot == 16) {
        if (s_has_16) ok = load_pack(&s_pack, "/sdcard/fonts/cjk16.bin");
        if (!ok && s_has_14) ok = load_pack(&s_pack, "/sdcard/fonts/cjk14.bin");
    }
    if (ok) {
        s_active_slot = slot;
        return &s_pack;
    }
    return NULL;
}

void cjk_font_init(void) {
    unload_pack(&s_pack);
    s_active_slot = 0;
    s_has_10 = s_has_12 = s_has_16 = s_has_14 = false;
    if (!byok_sd_is_mounted()) return;

    s_has_10 = file_exists("/sdcard/fonts/cjk10.bin");
    s_has_12 = file_exists("/sdcard/fonts/cjk12.bin");
    s_has_16 = file_exists("/sdcard/fonts/cjk16.bin");
    s_has_14 = file_exists("/sdcard/fonts/cjk14.bin");

    // Preload 12px pack for instant bookshelf & Zpix rendering
    if (s_has_12) ensure_slot(12);
    else if (s_has_10) ensure_slot(10);
    else if (s_has_16 || s_has_14) ensure_slot(16);
}

void cjk_font_deinit(void) {
    unload_pack(&s_pack);
    s_active_slot = 0;
    s_has_10 = s_has_12 = s_has_16 = s_has_14 = false;
}

bool cjk_font_has_size(int px) {
    if (px == 10) return s_has_10;
    if (px == 12) return s_has_12;
    if (px == 16 || px == 14) return s_has_16 || s_has_14;
    return false;
}

static const bfnt_pack_t *pick_cjk_pack(rdr_font_mode_t mode) {
    if (mode == RDR_FONT_SMALL_CJK) {
        if (s_has_10) return ensure_slot(10);
        if (s_has_12) return ensure_slot(12);
    } else if (mode == RDR_FONT_LARGE) {
        if (s_has_16 || s_has_14) return ensure_slot(16);
        if (s_has_12) return ensure_slot(12);
    } else {
        if (s_has_12) return ensure_slot(12);
        if (s_has_10) return ensure_slot(10);
        if (s_has_16 || s_has_14) return ensure_slot(16);
    }
    return NULL;
}

static bool pack_has_cp(const bfnt_pack_t *pk, uint32_t cp) {
    if (!pk || !pk->loaded) return false;
    for (uint32_t i = 0; i < pk->num_ranges; i++) {
        uint32_t s = pk->ranges[i].cp_start;
        if (cp >= s && cp < s + pk->ranges[i].cp_count) return true;
    }
    return false;
}

static bool lookup_glyph_rows(const bfnt_pack_t *pk, uint32_t cp, uint16_t *out_rows) {
    if (!pk || !pk->loaded) return false;
    uint32_t gidx = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < pk->num_ranges; i++) {
        uint32_t s = pk->ranges[i].cp_start;
        if (cp >= s && cp < s + pk->ranges[i].cp_count) {
            gidx = pk->ranges[i].base_idx + (cp - s);
            break;
        }
    }
    if (gidx == 0xFFFFFFFFu) return false;

    size_t gbytes = (size_t)pk->glyph_h * 2;
    size_t byte_off = (size_t)gidx * gbytes;
    uint8_t raw[32];
    if (pk->ram_data) {
        if (byte_off + gbytes > pk->ram_size) return false;
        memcpy(raw, pk->ram_data + byte_off, gbytes);
    } else if (pk->sd_fp) {
        fseek(pk->sd_fp, (long)(pk->data_offset + byte_off), SEEK_SET);
        if (fread(raw, 1, gbytes, pk->sd_fp) != gbytes) return false;
    } else {
        return false;
    }

    for (int r = 0; r < pk->glyph_h; r++) {
        out_rows[r] = ((uint16_t)raw[r * 2] << 8) | (uint16_t)raw[r * 2 + 1];
    }
    return true;
}

uint32_t utf8_next(const char **p, const char *end) {
    if (!p || !*p || *p >= end) return 0;
    const uint8_t *s = (const uint8_t *)(*p);
    uint8_t c0 = s[0];
    if (c0 < 0x80) {
        *p += 1;
        return c0;
    } else if ((c0 & 0xE0) == 0xC0 && (*p + 2) <= end && (s[1] & 0xC0) == 0x80) {
        *p += 2;
        return ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
    } else if ((c0 & 0xF0) == 0xE0 && (*p + 3) <= end &&
               (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *p += 3;
        return ((uint32_t)(c0 & 0x0F) << 12) |
               ((uint32_t)(s[1] & 0x3F) << 6) |
               (uint32_t)(s[2] & 0x3F);
    } else if ((c0 & 0xF8) == 0xF0 && (*p + 4) <= end &&
               (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *p += 4;
        return ((uint32_t)(c0 & 0x07) << 18) |
               ((uint32_t)(s[1] & 0x3F) << 12) |
               ((uint32_t)(s[2] & 0x3F) << 6) |
               (uint32_t)(s[3] & 0x3F);
    }
    *p += 1;
    return '?';
}

// Normalize Traditional Chinese vertical presentation forms, small CJK variants, and Unicode spaces
// so vertical-authored Traditional Chinese EPUBs read naturally horizontally!
static uint32_t normalize_cp(uint32_t cp) {
    // Invisible zero-width / formatting controls
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) ||
        cp == 0x2060 || cp == 0xFEFF || cp == 0x00AD) {
        return 0;
    }
    // Non-breaking & typographic spaces -> regular space
    if (cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F) {
        return ' ';
    }
    if (cp == 0x2010 || cp == 0x2011) return '-';

    // Vertical presentation forms (U+FE10..U+FE19, U+FE30..U+FE48) & Small forms (U+FE50..U+FE6B)
    switch (cp) {
        case 0xFE10: case 0xFE50: return 0xFF0C; // ，
        case 0xFE11: case 0xFE51: return 0x3001; // 、
        case 0xFE12: case 0xFE52: return 0x3002; // 。
        case 0xFE13: case 0xFE30: case 0xFE55: return 0xFF1A; // ：
        case 0xFE14: case 0xFE54: return 0xFF1B; // ；
        case 0xFE15: case 0xFE57: return 0xFF01; // ！
        case 0xFE16: case 0xFE56: return 0xFF1F; // ？
        case 0xFE17: return 0x3016; // 〖
        case 0xFE18: return 0x3017; // 〗
        case 0xFE19: return 0x2026; // …
        case 0xFE31: case 0xFE32: case 0xFE58: return 0x2014; // —
        case 0xFE33: case 0xFE34: return '_';
        case 0xFE35: case 0xFE59: return 0xFF08; // （
        case 0xFE36: case 0xFE5A: return 0xFF09; // ）
        case 0xFE37: case 0xFE5B: return 0xFF5B; // ｛
        case 0xFE38: case 0xFE5C: return 0xFF5D; // ｝
        case 0xFE39: case 0xFE5D: return 0x3014; // 〔
        case 0xFE3A: case 0xFE5E: return 0x3015; // 〕
        case 0xFE3B: return 0x3010; // 【
        case 0xFE3C: return 0x3011; // 】
        case 0xFE3D: return 0x300A; // 《
        case 0xFE3E: return 0x300B; // 》
        case 0xFE3F: return 0x3008; // 〈
        case 0xFE40: return 0x3009; // 〉
        case 0xFE41: return 0x300C; // 「
        case 0xFE42: return 0x300D; // 」
        case 0xFE43: return 0x300E; // 『
        case 0xFE44: return 0x300F; // 』
        case 0xFE47: return 0xFF3B; // ［
        case 0xFE48: return 0xFF3D; // ］
        case 0xFE62: return '+';
        case 0xFE63: return '-';
        case 0xFE64: return '<';
        case 0xFE65: return '>';
        case 0xFE66: return '=';
        case 0xFE69: return '$';
        case 0xFE6A: return '%';
        default: return cp;
    }
}

// Proportional / narrow symbols inside BFNT packs that look much crisper with tight ink-trimmed advance
static bool is_proportional_bfnt_cp(uint32_t cp) {
    return (cp >= 0x00A1 && cp <= 0x00FF) || // Latin-1 Supplement (· × ÷ ± ° é è ü ö)
           (cp >= 0x0391 && cp <= 0x03C9) || // Greek (α β γ θ λ μ π σ Σ Ω)
           (cp >= 0x2018 && cp <= 0x201D) || // Curly quotes (‘ ’ “ ”)
           (cp >= 0x2190 && cp <= 0x2199) || // Arrows (← ↑ → ↓)
           (cp >= 0x2200 && cp <= 0x22FF);   // Math operators (− ≤ ≥ ∞ ∈ ∑ ⊕ ≡ ∶)
}

// Compute tight horizontal ink bounds [min_x, max_x] of a BFNT glyph
static bool glyph_ink_xbounds(const uint16_t *rows, int gh, int gw, int *out_min, int *out_max) {
    int lo = gw, hi = -1;
    for (int r = 0; r < gh; r++) {
        uint16_t bits = rows[r];
        if (!bits) continue;
        for (int c = 0; c < gw; c++) {
            if ((bits >> (15 - c)) & 1) {
                if (c < lo) lo = c;
                if (c > hi) hi = c;
            }
        }
    }
    if (hi < lo) return false;
    *out_min = lo;
    *out_max = hi;
    return true;
}

// Graceful ASCII fallback for common typographic Unicode punctuation if CJK font missing
static char unicode_ascii_fallback(uint32_t cp) {
    switch (cp) {
        case 0x00A0: return ' ';
        case 0x00B7: case 0x2022: case 0x30FB: return '.';
        case 0x00D7: return 'x';
        case 0x2013: case 0x2014: case 0x2015: case 0x2212: return '-';
        case 0x2018: case 0x2019: return '\'';
        case 0x201C: case 0x201D: return '"';
        case 0x2026: return '.';
        case 0x3000: return ' ';
        default: return 0;
    }
}

int rdr_line_height(rdr_font_mode_t mode) {
    switch (mode) {
        case RDR_FONT_SMALL_CJK: return s_has_10 ? 11 : 13; // 6 crisp Fusion 10px lines (9px ink + 2px gap!)
        case RDR_FONT_LARGE:     return s_has_16 ? 17 : 16; // 4 unclipped 16x16 Songti lines in 68px area
        case RDR_FONT_TINY_EN:   return 9;                  // 7 airy English lines (CJK rows auto-expand to 13px)
        default:                 return 13;                 // 5 crisp Zpix 12x12 CJK lines
    }
}

int rdr_char_width(uint32_t cp, rdr_font_mode_t mode) {
    cp = normalize_cp(cp);
    if (cp == 0) return 0;

    if (cp < 0x80) {
        if (mode == RDR_FONT_LARGE) return 8;
        if (mode == RDR_FONT_TINY_EN || mode == RDR_FONT_SMALL_CJK) return 6; // 5px glyph + 1px gap
        return 6;
    }
    const bfnt_pack_t *pk = pick_cjk_pack(mode);
    if (pk && pack_has_cp(pk, cp)) {
        if (is_proportional_bfnt_cp(cp)) {
            uint16_t rows[16];
            int lo = 0, hi = 0;
            if (lookup_glyph_rows(pk, cp, rows) && glyph_ink_xbounds(rows, pk->glyph_h, pk->glyph_w, &lo, &hi)) {
                int ink_w = hi - lo + 1;
                int adv = ink_w + 2;
                if (adv < 4) adv = 4;
                if (adv > pk->glyph_w) adv = pk->glyph_w;
                return adv;
            }
            return (cp == 0x2018 || cp == 0x2019) ? 4 : 7;
        }
        if (mode == RDR_FONT_TINY_EN && (cp == 0x2013 || cp == 0x2014 || cp == 0x2026)) {
            return (cp == 0x2026) ? 10 : 7;
        }
        // 16x16 GB18030 & 10x10 Fusion Pixel both have built-in 1px right margin; 12x12 Zpix gets +1px gap
        return (pk->glyph_w >= 16 || pk->glyph_w <= 10) ? pk->glyph_w : (pk->glyph_w + 1);
    }
    if (unicode_ascii_fallback(cp)) {
        return rdr_char_width((uint32_t)unicode_ascii_fallback(cp), mode);
    }
    return (mode == RDR_FONT_LARGE) ? 16 : (mode == RDR_FONT_SMALL_CJK ? 10 : 12);
}

int rdr_draw_cp(int x, int y, uint32_t cp, rdr_font_mode_t mode, bool invert) {
    cp = normalize_cp(cp);
    if (cp == 0) return 0;

    if (cp < 0x80) {
        char c = (cp >= 32 && cp <= 126) ? (char)cp : ' ';
        if (mode == RDR_FONT_LARGE) {
            byok_gfx_char7x12(x, y + 2, c, invert);
            return 8;
        } else if (mode == RDR_FONT_TINY_EN || mode == RDR_FONT_SMALL_CJK) {
            byok_gfx_char5x7(x, y + 1, c, invert);
            return 6;
        } else {
            byok_gfx_char6x8(x, y + 2, c, invert);
            return 6;
        }
    }

    const bfnt_pack_t *pk = pick_cjk_pack(mode);
    uint16_t rows[16];
    if (pk && lookup_glyph_rows(pk, cp, rows)) {
        int gh = pk->glyph_h;
        int gw = pk->glyph_w;

        // Trim leading empty margin on proportional glyphs (curly quotes, Latin-1, Greek, arrows, math)
        if (is_proportional_bfnt_cp(cp)) {
            int lo = 0, hi = 0;
            if (glyph_ink_xbounds(rows, gh, gw, &lo, &hi)) {
                int ink_w = hi - lo + 1;
                int adv = ink_w + 2;
                if (adv < 4) adv = 4;
                if (adv > gw) adv = gw;
                int x_pad = (cp == 0x2018 || cp == 0x201C || cp == 0x00B7 || cp >= 0x2190) ? 1 : 0;
                int y_off = 0;
                if (mode == RDR_FONT_TINY_EN) {
                    y_off = (cp >= 0x2018 && cp <= 0x201D) ? -1 : -2;
                }
                for (int r = 0; r < gh; r++) {
                    uint16_t bits = rows[r];
                    if (!bits && !invert) continue;
                    int py = y + y_off + r;
                    if (py < 0) continue;
                    for (int c = lo; c <= hi; c++) {
                        bool on = ((bits >> (15 - c)) & 1) != 0;
                        if (invert || on) {
                            byok_gfx_pixel(x + x_pad + (c - lo), py, invert ? !on : true);
                        }
                    }
                }
                return adv;
            }
        }

        // In Compact EN mode, draw em/en dashes and ellipsis centered inside the 9px English row
        if (mode == RDR_FONT_TINY_EN && (cp == 0x2013 || cp == 0x2014 || cp == 0x2026)) {
            bool ink = !invert;
            if (cp == 0x2026) {
                byok_gfx_fill_rect(x + 1, y + 6, 1, 1, ink);
                byok_gfx_fill_rect(x + 4, y + 6, 1, 1, ink);
                byok_gfx_fill_rect(x + 7, y + 6, 1, 1, ink);
                return 10;
            } else {
                byok_gfx_hline(x + 1, y + 4, (cp == 0x2014) ? 5 : 4, ink);
                return 7;
            }
        }

        int adv = rdr_char_width(cp, mode);
        for (int r = 0; r < gh; r++) {
            uint16_t bits = rows[r];
            for (int c = 0; c < gw; c++) {
                bool on = ((bits >> (15 - c)) & 1) != 0;
                if (invert || on) {
                    byok_gfx_pixel(x + c, y + r, invert ? !on : true);
                }
            }
        }
        return adv;
    }

    char fb = unicode_ascii_fallback(cp);
    if (fb) return rdr_draw_cp(x, y, (uint32_t)fb, mode, invert);

    // Unmapped glyph placeholder: clean hollow rectangle
    int bw = (mode == RDR_FONT_LARGE) ? 10 : 8;
    int bh = (mode == RDR_FONT_LARGE) ? 11 : 9;
    byok_gfx_rect(x + 1, y + 1, bw, bh, !invert);
    return bw + 2;
}

int rdr_draw_utf8_max(int x, int y, const char *s, int max_x, rdr_font_mode_t mode, bool invert) {
    if (!s) return x;
    const char *p = s;
    const char *end = s + strlen(s);
    int cx = x;
    while (p < end) {
        uint32_t cp = utf8_next(&p, end);
        if (cp == 0 || cp == '\n' || cp == '\r') break;
        int adv = rdr_char_width(cp, mode);
        if (cx + adv > max_x) break;
        rdr_draw_cp(cx, y, cp, mode, invert);
        cx += adv;
    }
    return cx;
}

int rdr_draw_utf8_ellip(int x, int y, const char *s, int max_x, rdr_font_mode_t mode, bool invert) {
    if (!s) return x;
    const char *p = s;
    const char *end = s + strlen(s);

    // Quick measure to see if whole string fits inside [x, max_x]
    int total_w = 0;
    const char *mp = p;
    bool overflow = false;
    while (mp < end) {
        uint32_t cp = utf8_next(&mp, end);
        if (cp == 0 || cp == '\n' || cp == '\r') break;
        total_w += rdr_char_width(cp, mode);
        if (x + total_w > max_x) {
            overflow = true;
            break;
        }
    }
    if (!overflow) {
        return rdr_draw_utf8_max(x, y, s, max_x, mode, invert);
    }

    int ellip_w = 8;
    int lim_x = max_x - ellip_w;
    if (lim_x < x) lim_x = x;
    int cx = rdr_draw_utf8_max(x, y, s, lim_x, mode, invert);
    bool ink = !invert;
    byok_gfx_fill_rect(cx + 1, y + 8, 1, 2, ink);
    byok_gfx_fill_rect(cx + 4, y + 8, 1, 2, ink);
    byok_gfx_fill_rect(cx + 7, y + 8, 1, 2, ink);
    return cx + ellip_w;
}
