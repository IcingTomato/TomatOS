#include "cjk_font.h"
#include "byok_bsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "cjk_font";

#define MAX_FONT_RANGES 8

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
    uint8_t     *ram_data;     // Full font bitmap data cached in PSRAM (O(1) instant lookup!)
    size_t       ram_size;
    FILE        *sd_fp;        // Fallback file handle if PSRAM was unavailable
} bfnt_pack_t;

static bfnt_pack_t s_f12;
static bfnt_pack_t s_fbig; // 16x16 GB18030 Bitmap (falls back to legacy cjk14.bin if present)

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool load_pack(bfnt_pack_t *pk, const char *path) {
    memset(pk, 0, sizeof(*pk));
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

    // Load entire bitmap table into 2 MB PSRAM so page flips are 100% RAM-speed (<1ms!)
    uint8_t *mem = heap_caps_malloc(data_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem) {
        fseek(f, (long)pk->data_offset, SEEK_SET);
        if (fread(mem, 1, data_sz, f) == data_sz) {
            pk->ram_data = mem;
            pk->ram_size = data_sz;
            fclose(f);
            pk->loaded = true;
            ESP_LOGI(TAG, "Loaded %s into PSRAM (%u KB, %dx%d)",
                     path, (unsigned)(data_sz / 1024), pk->glyph_w, pk->glyph_h);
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

static void unload_pack(bfnt_pack_t *pk) {
    if (pk->ram_data) free(pk->ram_data);
    if (pk->sd_fp) fclose(pk->sd_fp);
    memset(pk, 0, sizeof(*pk));
}

void cjk_font_init(void) {
    if (!byok_sd_is_mounted()) return;
    load_pack(&s_f12, "/sdcard/fonts/cjk12.bin");
    if (!load_pack(&s_fbig, "/sdcard/fonts/cjk16.bin")) {
        load_pack(&s_fbig, "/sdcard/fonts/cjk14.bin");
    }
}

void cjk_font_deinit(void) {
    unload_pack(&s_f12);
    unload_pack(&s_fbig);
}

bool cjk_font_has_size(int px) {
    if (px == 12) return s_f12.loaded;
    if (px == 16 || px == 14) return s_fbig.loaded;
    return false;
}

static const bfnt_pack_t *pick_cjk_pack(rdr_font_mode_t mode) {
    if (mode == RDR_FONT_LARGE) {
        if (s_fbig.loaded) return &s_fbig;
        if (s_f12.loaded) return &s_f12;
    } else {
        if (s_f12.loaded) return &s_f12;
        if (s_fbig.loaded) return &s_fbig;
    }
    return NULL;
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

static bool is_cjk_or_wide(uint32_t cp) {
    return (cp >= 0x2000 && cp <= 0x206F) ||
           (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xFF00 && cp <= 0xFF60);
}

static bool is_narrow_typo_punct(uint32_t cp) {
    return (cp >= 0x2018 && cp <= 0x201D); // ‘ ’ ‚ ‛ “ ”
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
        case 0x2013: case 0x2014: case 0x2015: return '-';
        case 0x2018: case 0x2019: return '\'';
        case 0x201C: case 0x201D: return '"';
        case 0x2022: case 0x00B7: return '.';
        case 0x2026: return '.';
        case 0x3000: return ' ';
        default: return 0;
    }
}

int rdr_line_height(rdr_font_mode_t mode) {
    switch (mode) {
        case RDR_FONT_LARGE:   return s_fbig.loaded && s_fbig.glyph_h >= 16 ? 17 : 16; // 4 crisp lines in 68px area
        case RDR_FONT_TINY_EN: return 9;  // 7 airy English lines (CJK rows auto-expand to 13px)
        default:               return 13; // 5 crisp Zpix 12x12 CJK lines in 66px area
    }
}

int rdr_char_width(uint32_t cp, rdr_font_mode_t mode) {
    if (cp < 0x80) {
        if (mode == RDR_FONT_LARGE) return 8;
        if (mode == RDR_FONT_TINY_EN) return 6; // 5px glyph + guaranteed 1px breathing gap
        return 6;
    }
    const bfnt_pack_t *pk = pick_cjk_pack(mode);
    if (pk && is_cjk_or_wide(cp)) {
        if (is_narrow_typo_punct(cp)) {
            uint16_t rows[16];
            int lo = 0, hi = 0;
            if (lookup_glyph_rows(pk, cp, rows) && glyph_ink_xbounds(rows, pk->glyph_h, pk->glyph_w, &lo, &hi)) {
                int ink_w = hi - lo + 1;
                // Opening quotes get 1px left + 1px right margin; closing quotes/apostrophes get 1px right margin
                return ink_w + ((cp == 0x2018 || cp == 0x201C) ? 2 : 2);
            }
            return (cp == 0x2018 || cp == 0x2019) ? 4 : 7;
        }
        if (mode == RDR_FONT_TINY_EN && (cp == 0x2013 || cp == 0x2014 || cp == 0x2026)) {
            return (cp == 0x2026) ? 10 : 7;
        }
        // 16x16 GB18030 already has built-in 1px right margin; 12x12 Zpix benefits from +1px gap
        return (pk->glyph_w >= 16) ? pk->glyph_w : (pk->glyph_w + 1);
    }
    if (unicode_ascii_fallback(cp)) {
        return rdr_char_width((uint32_t)unicode_ascii_fallback(cp), mode);
    }
    return (mode == RDR_FONT_LARGE) ? 16 : 12;
}

int rdr_draw_cp(int x, int y, uint32_t cp, rdr_font_mode_t mode, bool invert) {
    if (cp < 0x80) {
        char c = (cp >= 32 && cp <= 126) ? (char)cp : ' ';
        if (mode == RDR_FONT_LARGE) {
            byok_gfx_char7x12(x, y + 2, c, invert);
            return 8;
        } else if (mode == RDR_FONT_TINY_EN) {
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

        // Trim empty leading margin on right-aligned curly quotes (‘ ’ “ ”) so opening quotes never collide with the next letter!
        if (is_narrow_typo_punct(cp)) {
            int lo = 0, hi = 0;
            if (glyph_ink_xbounds(rows, gh, gw, &lo, &hi)) {
                int ink_w = hi - lo + 1;
                int x_pad = (cp == 0x2018 || cp == 0x201C) ? 1 : 0; // tiny breathing room on left of opening quote
                int y_off = (mode == RDR_FONT_TINY_EN) ? -1 : 0;    // align neatly with 5x7 cap top
                for (int r = 0; r < gh; r++) {
                    uint16_t bits = rows[r];
                    if (!bits && !invert) continue;
                    for (int c = lo; c <= hi; c++) {
                        bool on = ((bits >> (15 - c)) & 1) != 0;
                        if (invert || on) {
                            byok_gfx_pixel(x + x_pad + (c - lo), y + y_off + r, invert ? !on : true);
                        }
                    }
                }
                return ink_w + 2;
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
        const char *prev = p;
        uint32_t cp = utf8_next(&p, end);
        if (cp == 0 || cp == '\n' || cp == '\r') break;
        int adv = rdr_char_width(cp, mode);
        if (cx + adv > max_x) break;
        rdr_draw_cp(cx, y, cp, mode, invert);
        cx += adv;
        (void)prev;
    }
    return cx;
}
