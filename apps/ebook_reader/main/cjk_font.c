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
#define MAX_GLYPH_H     32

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
    uint8_t     *ram_data; // Full font bitmap table cached in 8 MB OPI PSRAM
    size_t       ram_size;
    FILE        *sd_fp;
} bfnt_pack_t;

// Cache active pack + quick ASCII advance cache for proportional Georgia Latin glyphs!
static bfnt_pack_t s_pack;
static int         s_active_slot = 0; // 16, 20, 24, 28
static bool        s_has[4] = {false, false, false, false}; // 16, 20, 24, 28
static uint8_t     s_ascii_adv[128];
static uint8_t     s_ascii_lo[128];
static bool        s_ascii_valid = false;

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
    s_ascii_valid = false;
}

static bool lookup_glyph_rows(const bfnt_pack_t *pk, uint32_t cp, uint32_t *out_rows) {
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

    size_t rb = pk->row_bytes;
    size_t gbytes = (size_t)pk->glyph_h * rb;
    size_t byte_off = (size_t)gidx * gbytes;
    uint8_t raw[MAX_GLYPH_H * 4];
    if (gbytes > sizeof(raw)) return false;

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
        const uint8_t *rp = raw + (size_t)r * rb;
        uint32_t bits = 0;
        if (rb == 2)      bits = ((uint32_t)rp[0] << 24) | ((uint32_t)rp[1] << 16);
        else if (rb == 3) bits = ((uint32_t)rp[0] << 24) | ((uint32_t)rp[1] << 16) | ((uint32_t)rp[2] << 8);
        else if (rb == 4) bits = ((uint32_t)rp[0] << 24) | ((uint32_t)rp[1] << 16) | ((uint32_t)rp[2] << 8) | (uint32_t)rp[3];
        else if (rb == 1) bits = ((uint32_t)rp[0] << 24);
        out_rows[r] = bits;
    }
    return true;
}

static bool glyph_ink_xbounds(const uint32_t *rows, int gh, int gw, int *out_min, int *out_max) {
    int lo = gw, hi = -1;
    for (int r = 0; r < gh; r++) {
        uint32_t bits = rows[r];
        if (!bits) continue;
        for (int c = 0; c < gw; c++) {
            if ((bits >> (31 - c)) & 1u) {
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

static bool pack_has_cp(const bfnt_pack_t *pk, uint32_t cp) {
    if (!pk || !pk->loaded) return false;
    for (uint32_t i = 0; i < pk->num_ranges; i++) {
        uint32_t s = pk->ranges[i].cp_start;
        if (cp >= s && cp < s + pk->ranges[i].cp_count) return true;
    }
    return false;
}

static void build_ascii_metrics(const bfnt_pack_t *pk) {
    memset(s_ascii_adv, 0, sizeof(s_ascii_adv));
    memset(s_ascii_lo, 0, sizeof(s_ascii_lo));
    s_ascii_valid = false;
    if (!pk || !pk->loaded || !pack_has_cp(pk, 'A')) return;

    int sp = (pk->glyph_w * 32) / 100;
    if (sp < 5) sp = 5;
    s_ascii_adv[' '] = (uint8_t)sp;

    uint32_t rows[MAX_GLYPH_H];
    for (int ch = 33; ch <= 126; ch++) {
        int lo = 0, hi = 0;
        if (lookup_glyph_rows(pk, (uint32_t)ch, rows) &&
            glyph_ink_xbounds(rows, pk->glyph_h, pk->glyph_w, &lo, &hi)) {
            int ink_w = hi - lo + 1;
            int pad = (pk->glyph_w >= 24) ? 2 : 1;
            int adv = ink_w + pad + 1;
            if (adv < 4) adv = 4;
            if (adv > pk->glyph_w) adv = pk->glyph_w;
            s_ascii_adv[ch] = (uint8_t)adv;
            s_ascii_lo[ch]  = (uint8_t)lo;
        } else {
            s_ascii_adv[ch] = (uint8_t)(pk->glyph_w / 2);
            s_ascii_lo[ch]  = 0;
        }
    }
    s_ascii_valid = true;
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
    if (pk->num_ranges > MAX_FONT_RANGES || pk->glyph_h < 8 || pk->glyph_h > MAX_GLYPH_H ||
        pk->row_bytes < 1 || pk->row_bytes > 4) {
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

    uint8_t *mem = heap_caps_malloc(data_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem) {
        fseek(f, (long)pk->data_offset, SEEK_SET);
        if (fread(mem, 1, data_sz, f) == data_sz) {
            pk->ram_data = mem;
            pk->ram_size = data_sz;
            fclose(f);
            pk->loaded = true;
            build_ascii_metrics(pk);
            ESP_LOGI(TAG, "Loaded %s into PSRAM (%u KB, %dx%d rb=%d, %lu ranges)",
                     path, (unsigned)(data_sz / 1024), pk->glyph_w, pk->glyph_h,
                     pk->row_bytes, (unsigned long)pk->num_ranges);
            return true;
        }
        free(mem);
    }

    pk->sd_fp = f;
    pk->loaded = true;
    build_ascii_metrics(pk);
    ESP_LOGI(TAG, "Opened %s in SD-stream mode (%dx%d)", path, pk->glyph_w, pk->glyph_h);
    return true;
}

static const char *slot_path(int slot) {
    if (slot == 16) return "/sdcard/fonts/cjk16.bin";
    if (slot == 20) return "/sdcard/fonts/cjk20.bin";
    if (slot == 24) return "/sdcard/fonts/cjk24.bin";
    if (slot == 28) return "/sdcard/fonts/cjk28.bin";
    return "/sdcard/fonts/cjk20.bin";
}

static const char *slot_path_cap(int slot) {
    if (slot == 16) return "/sdcard/Fonts/cjk16.bin";
    if (slot == 20) return "/sdcard/Fonts/cjk20.bin";
    if (slot == 24) return "/sdcard/Fonts/cjk24.bin";
    if (slot == 28) return "/sdcard/Fonts/cjk28.bin";
    return "/sdcard/Fonts/cjk20.bin";
}

static bool has_slot_file(int slot) {
    return file_exists(slot_path(slot)) || file_exists(slot_path_cap(slot));
}

static const bfnt_pack_t *ensure_slot(int slot) {
    if (s_pack.loaded && s_active_slot == slot) return &s_pack;
    if (!byok_sd_is_mounted()) return NULL;

    unload_pack(&s_pack);
    s_active_slot = 0;

    bool ok = load_pack(&s_pack, slot_path(slot));
    if (!ok) ok = load_pack(&s_pack, slot_path_cap(slot));
    if (ok) {
        s_active_slot = slot;
        return &s_pack;
    }
    return NULL;
}

void cjk_font_init(void) {
    unload_pack(&s_pack);
    s_active_slot = 0;
    memset(s_has, 0, sizeof(s_has));
    if (!byok_sd_is_mounted()) return;

    s_has[0] = has_slot_file(16);
    s_has[1] = has_slot_file(20);
    s_has[2] = has_slot_file(24);
    s_has[3] = has_slot_file(28);

    // Preload 20px Songti (crisp default for 480x800 220-PPI E-Ink!)
    if (s_has[1])      ensure_slot(20);
    else if (s_has[2]) ensure_slot(24);
    else if (s_has[0]) ensure_slot(16);
    else if (s_has[3]) ensure_slot(28);
}

void cjk_font_deinit(void) {
    unload_pack(&s_pack);
    s_active_slot = 0;
    memset(s_has, 0, sizeof(s_has));
}

bool cjk_font_has_size(int px) {
    if (px == 16) return s_has[0];
    if (px == 20) return s_has[1];
    if (px == 24) return s_has[2];
    if (px == 28) return s_has[3];
    return false;
}

static const bfnt_pack_t *pick_pack(rdr_font_mode_t mode) {
    static const int pref[4][4] = {
        {16, 20, 24, 28},
        {20, 24, 16, 28},
        {24, 20, 28, 16},
        {28, 24, 20, 16},
    };
    int m = (mode < RDR_FONT_COUNT) ? (int)mode : 1;
    for (int k = 0; k < 4; k++) {
        int s = pref[m][k];
        if (cjk_font_has_size(s)) return ensure_slot(s);
    }
    return NULL;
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

static uint32_t normalize_cp(uint32_t cp) {
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) ||
        cp == 0x2060 || cp == 0xFEFF || cp == 0x00AD) {
        return 0;
    }
    if (cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F) {
        return ' ';
    }
    if (cp == 0x2010 || cp == 0x2011) return '-';
    switch (cp) {
        case 0xFE10: case 0xFE50: return 0xFF0C;
        case 0xFE11: case 0xFE51: return 0x3001;
        case 0xFE12: case 0xFE52: return 0x3002;
        case 0xFE13: case 0xFE30: case 0xFE55: return 0xFF1A;
        case 0xFE14: case 0xFE54: return 0xFF1B;
        case 0xFE15: case 0xFE57: return 0xFF01;
        case 0xFE16: case 0xFE56: return 0xFF1F;
        case 0xFE17: return 0x3016;
        case 0xFE18: return 0x3017;
        case 0xFE19: return 0x2026;
        case 0xFE31: case 0xFE32: case 0xFE58: return 0x2014;
        case 0xFE33: case 0xFE34: return '_';
        case 0xFE35: case 0xFE59: return 0xFF08;
        case 0xFE36: case 0xFE5A: return 0xFF09;
        case 0xFE37: case 0xFE5B: return 0xFF5B;
        case 0xFE38: case 0xFE5C: return 0xFF5D;
        case 0xFE39: case 0xFE5D: return 0x3014;
        case 0xFE3A: case 0xFE5E: return 0x3015;
        case 0xFE3B: return 0x3010;
        case 0xFE3C: return 0x3011;
        case 0xFE3D: return 0x300A;
        case 0xFE3E: return 0x300B;
        case 0xFE3F: return 0x3008;
        case 0xFE40: return 0x3009;
        case 0xFE41: return 0x300C;
        case 0xFE42: return 0x300D;
        case 0xFE43: return 0x300E;
        case 0xFE44: return 0x300F;
        case 0xFE47: return 0xFF3B;
        case 0xFE48: return 0xFF3D;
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

static bool is_proportional_bfnt_cp(uint32_t cp) {
    return (cp >= 0x00A1 && cp <= 0x00FF) ||
           (cp >= 0x0391 && cp <= 0x03C9) ||
           (cp >= 0x2018 && cp <= 0x201D) ||
           (cp >= 0x2190 && cp <= 0x2199) ||
           (cp >= 0x2200 && cp <= 0x22FF);
}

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

int rdr_glyph_height(rdr_font_mode_t mode) {
    const bfnt_pack_t *pk = pick_pack(mode);
    if (pk) return pk->glyph_h;
    if (mode == RDR_FONT_16) return 16;
    if (mode == RDR_FONT_20) return 20;
    if (mode == RDR_FONT_24) return 24;
    return 28;
}

int rdr_line_height(rdr_font_mode_t mode) {
    int gh = rdr_glyph_height(mode);
    // Airy book-like default leading (~1.35x glyph height on 220-PPI paper)
    return gh + (gh / 3) + 1;
}

int rdr_char_width(uint32_t cp, rdr_font_mode_t mode) {
    cp = normalize_cp(cp);
    if (cp == 0) return 0;

    const bfnt_pack_t *pk = pick_pack(mode);
    if (cp < 0x80) {
        if (pk && s_ascii_valid && cp >= 32 && cp <= 126) {
            return (int)s_ascii_adv[cp];
        }
        // Fallback to built-in crisp scaled 7x12 ASCII when pack lacks ASCII (e.g. legacy cjk16.bin)
        return (mode == RDR_FONT_16) ? 8 : 14;
    }

    if (pk && pack_has_cp(pk, cp)) {
        if (is_proportional_bfnt_cp(cp)) {
            uint32_t rows[MAX_GLYPH_H];
            int lo = 0, hi = 0;
            if (lookup_glyph_rows(pk, cp, rows) && glyph_ink_xbounds(rows, pk->glyph_h, pk->glyph_w, &lo, &hi)) {
                int adv = (hi - lo + 1) + 3;
                if (adv < 6) adv = 6;
                if (adv > pk->glyph_w) adv = pk->glyph_w;
                return adv;
            }
            return pk->glyph_w / 2;
        }
        return pk->glyph_w + ((pk->glyph_w >= 20) ? 1 : 0);
    }

    char fb = unicode_ascii_fallback(cp);
    if (fb) return rdr_char_width((uint32_t)fb, mode);
    return rdr_glyph_height(mode);
}

int rdr_draw_cp(int x, int y, uint32_t cp, rdr_font_mode_t mode, bool invert) {
    cp = normalize_cp(cp);
    if (cp == 0) return 0;

    const bfnt_pack_t *pk = pick_pack(mode);
    uint32_t rows[MAX_GLYPH_H];

    if (cp < 0x80) {
        if (pk && s_ascii_valid && cp >= 32 && cp <= 126) {
            int adv = (int)s_ascii_adv[cp];
            if (cp == ' ') {
                if (invert) byok_gfx_fill_rect(x, y, adv, pk->glyph_h, true);
                return adv;
            }
            if (lookup_glyph_rows(pk, cp, rows)) {
                int lo = (int)s_ascii_lo[cp];
                int gh = pk->glyph_h;
                int gw = pk->glyph_w;
                if (invert) byok_gfx_fill_rect(x, y, adv, gh, true);
                for (int r = 0; r < gh; r++) {
                    uint32_t bits = rows[r];
                    if (!bits) continue;
                    for (int c = lo; c < gw; c++) {
                        if ((bits >> (31 - c)) & 1u) {
                            byok_gfx_pixel(x + (c - lo) + 1, y + r, !invert);
                        }
                    }
                }
            }
            return adv;
        }
        char c = (cp >= 32 && cp <= 126) ? (char)cp : ' ';
        if (mode == RDR_FONT_16) {
            byok_gfx_char7x12(x, y + 2, c, invert);
            return 8;
        } else {
            byok_gfx_char7x12_s(x, y, c, 2, invert);
            return 14;
        }
    }

    if (pk && lookup_glyph_rows(pk, cp, rows)) {
        int gh = pk->glyph_h;
        int gw = pk->glyph_w;

        if (is_proportional_bfnt_cp(cp)) {
            int lo = 0, hi = 0;
            if (glyph_ink_xbounds(rows, gh, gw, &lo, &hi)) {
                int adv = (hi - lo + 1) + 3;
                if (adv < 6) adv = 6;
                if (adv > gw) adv = gw;
                if (invert) byok_gfx_fill_rect(x, y, adv, gh, true);
                for (int r = 0; r < gh; r++) {
                    uint32_t bits = rows[r];
                    if (!bits) continue;
                    for (int c = lo; c <= hi; c++) {
                        if ((bits >> (31 - c)) & 1u) {
                            byok_gfx_pixel(x + 1 + (c - lo), y + r, !invert);
                        }
                    }
                }
                return adv;
            }
        }

        int adv = rdr_char_width(cp, mode);
        if (invert) byok_gfx_fill_rect(x, y, adv, gh, true);
        for (int r = 0; r < gh; r++) {
            uint32_t bits = rows[r];
            if (!bits) continue;
            for (int c = 0; c < gw; c++) {
                if ((bits >> (31 - c)) & 1u) {
                    byok_gfx_pixel(x + c, y + r, !invert);
                }
            }
        }
        return adv;
    }

    char fb = unicode_ascii_fallback(cp);
    if (fb) return rdr_draw_cp(x, y, (uint32_t)fb, mode, invert);

    int bw = rdr_glyph_height(mode) - 4;
    byok_gfx_rect(x + 2, y + 2, bw, bw, !invert);
    return bw + 4;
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

    int ellip_w = 18;
    int lim_x = max_x - ellip_w;
    if (lim_x < x) lim_x = x;
    int cx = rdr_draw_utf8_max(x, y, s, lim_x, mode, invert);
    int gh = rdr_glyph_height(mode);
    bool ink = !invert;
    byok_gfx_fill_rect(cx + 2,  y + gh - 5, 3, 3, ink);
    byok_gfx_fill_rect(cx + 8,  y + gh - 5, 3, 3, ink);
    byok_gfx_fill_rect(cx + 14, y + gh - 5, 3, 3, ink);
    return cx + ellip_w;
}
