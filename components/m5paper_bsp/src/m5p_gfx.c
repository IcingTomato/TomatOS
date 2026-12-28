// M5Stack PaperMono-Lite 480x800 / 800x480 1-bit Graphics Library for TomatOS
// Supports dynamic screen dimensions (portrait & landscape), integer scaling for 220 PPI E-Ink,
// ordered dithering gray fills, crisp lines/circles, 2x status icons, and instant E-Ink toasts!

#include "byok_bsp.h"
#include "font5x7_mono.h"
#include "font7x12_bold.h"
#include "font_ui5.h"
#include "glcdfont_5x7.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void byok_gfx_clear(bool white) {
    byok_lcd_clear(white);
}

void byok_gfx_pixel(int x, int y, bool ink) {
    int w = BYOK_LCD_W;
    int h = BYOK_LCD_H;
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    uint8_t *fb = byok_lcd_framebuffer();
    if (!fb) return;
    int idx = y * (w >> 3) + (x >> 3);
    uint8_t mask = (uint8_t)(0x80u >> (x & 7));
    if (ink) fb[idx] |= mask;
    else     fb[idx] &= (uint8_t)~mask;
}

void byok_gfx_hline(int x, int y, int w, bool ink) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (y < 0 || y >= sh || w <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w;
    if (x1 > sw) x1 = sw;
    if (x0 >= x1) return;
    uint8_t *row = byok_lcd_framebuffer() + y * (sw >> 3);
    // Fast byte-aligned fill when spanning whole bytes
    while (x0 < x1 && (x0 & 7)) {
        uint8_t m = (uint8_t)(0x80u >> (x0 & 7));
        if (ink) row[x0 >> 3] |= m; else row[x0 >> 3] &= (uint8_t)~m;
        x0++;
    }
    int nbytes = (x1 - x0) >> 3;
    if (nbytes > 0) {
        memset(row + (x0 >> 3), ink ? 0xFF : 0x00, (size_t)nbytes);
        x0 += nbytes << 3;
    }
    while (x0 < x1) {
        uint8_t m = (uint8_t)(0x80u >> (x0 & 7));
        if (ink) row[x0 >> 3] |= m; else row[x0 >> 3] &= (uint8_t)~m;
        x0++;
    }
}

void byok_gfx_vline(int x, int y, int h, bool ink) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (x < 0 || x >= sw || h <= 0) return;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h;
    if (y1 > sh) y1 = sh;
    uint8_t *fb = byok_lcd_framebuffer();
    int stride = sw >> 3;
    int bx = x >> 3;
    uint8_t m = (uint8_t)(0x80u >> (x & 7));
    for (int py = y0; py < y1; py++) {
        if (ink) fb[py * stride + bx] |= m;
        else     fb[py * stride + bx] &= (uint8_t)~m;
    }
}

void byok_gfx_rect(int x, int y, int w, int h, bool ink) {
    if (w <= 0 || h <= 0) return;
    byok_gfx_hline(x, y, w, ink);
    byok_gfx_hline(x, y + h - 1, w, ink);
    byok_gfx_vline(x, y, h, ink);
    byok_gfx_vline(x + w - 1, y, h, ink);
}

void byok_gfx_fill_rect(int x, int y, int w, int h, bool ink) {
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) byok_gfx_hline(x, y + j, w, ink);
}

void byok_gfx_fill_gray(int x, int y, int w, int h, int level) {
    if (w <= 0 || h <= 0) return;
    if (level <= 0) { byok_gfx_fill_rect(x, y, w, h, false); return; }
    if (level >= 3) { byok_gfx_fill_rect(x, y, w, h, true); return; }
    for (int j = 0; j < h; j++) {
        int py = y + j;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            bool ink = (level == 1) ? (((px & 1) == 0) && ((py & 1) == 0)) : (((px + py) & 1) == 0);
            byok_gfx_pixel(px, py, ink);
        }
    }
}

void byok_gfx_invert_rect(int x, int y, int w, int h) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int stride = sw >> 3;
    uint8_t *fb = byok_lcd_framebuffer();
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if (py < 0 || py >= sh) continue;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            if (px < 0 || px >= sw) continue;
            fb[py * stride + (px >> 3)] ^= (uint8_t)(0x80u >> (px & 7));
        }
    }
}

void byok_gfx_line(int x0, int y0, int x1, int y1, bool ink) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        byok_gfx_pixel(x0, y0, ink);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void byok_gfx_circle(int cx, int cy, int r, bool ink) {
    int x = r, y = 0, err = 1 - x;
    while (x >= y) {
        byok_gfx_pixel(cx + x, cy + y, ink);
        byok_gfx_pixel(cx + y, cy + x, ink);
        byok_gfx_pixel(cx - y, cy + x, ink);
        byok_gfx_pixel(cx - x, cy + y, ink);
        byok_gfx_pixel(cx - x, cy - y, ink);
        byok_gfx_pixel(cx - y, cy - x, ink);
        byok_gfx_pixel(cx + y, cy - x, ink);
        byok_gfx_pixel(cx + x, cy - y, ink);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
}

static inline int round_row_inset(int dy, int h, int r) {
    if (r <= 0 || h < 3) return 0;
    int dist = dy;
    if (h - 1 - dy < dist) dist = h - 1 - dy;
    if (r >= 2 && h >= 6) {
        if (dist == 0) return 2;
        if (dist == 1) return 1;
        return 0;
    }
    return (dist == 0) ? 1 : 0;
}

void byok_gfx_round_rect(int x, int y, int w, int h, int r, bool ink) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0 || w < 5 || h < 5) {
        byok_gfx_rect(x, y, w, h, ink);
        return;
    }
    int rad = (r >= 2 && w >= 6 && h >= 6) ? 2 : 1;
    byok_gfx_hline(x + rad, y, w - 2 * rad, ink);
    byok_gfx_hline(x + rad, y + h - 1, w - 2 * rad, ink);
    byok_gfx_vline(x, y + rad, h - 2 * rad, ink);
    byok_gfx_vline(x + w - 1, y + rad, h - 2 * rad, ink);
    if (rad == 2) {
        byok_gfx_pixel(x + 1, y + 1, ink);
        byok_gfx_pixel(x + w - 2, y + 1, ink);
        byok_gfx_pixel(x + 1, y + h - 2, ink);
        byok_gfx_pixel(x + w - 2, y + h - 2, ink);
    }
}

void byok_gfx_fill_round_rect(int x, int y, int w, int h, int r, bool ink) {
    if (w <= 0 || h <= 0) return;
    for (int dy = 0; dy < h; dy++) {
        int ins = round_row_inset(dy, h, r);
        int rw = w - 2 * ins;
        if (rw > 0) byok_gfx_hline(x + ins, y + dy, rw, ink);
    }
}

void byok_gfx_invert_round_rect_clip(int x, int y, int w, int h, int r,
                                     int cx0, int cy0, int cx1, int cy1) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int stride = sw >> 3;
    if (w <= 0 || h <= 0) return;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > sw) cx1 = sw;
    if (cy1 > sh) cy1 = sh;
    uint8_t *fb = byok_lcd_framebuffer();
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if (py < cy0 || py >= cy1) continue;
        int ins = round_row_inset(dy, h, r);
        int x0 = x + ins;
        int x1 = x + w - ins;
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        for (int px = x0; px < x1; px++) {
            fb[py * stride + (px >> 3)] ^= (uint8_t)(0x80u >> (px & 7));
        }
    }
}

void byok_gfx_invert_round_rect(int x, int y, int w, int h, int r) {
    byok_gfx_invert_round_rect_clip(x, y, w, h, r, 0, 0, BYOK_LCD_W, BYOK_LCD_H);
}

// ---------- Bitmap Fonts ----------

static const uint8_t FONT3X5[95][5] = {
    {0,0,0,0,0}, {2,2,2,0,2}, {5,5,0,0,0}, {5,7,5,7,5}, {3,6,2,3,6},
    {5,1,2,4,5}, {2,5,2,5,3}, {2,2,0,0,0}, {1,2,2,2,1}, {4,2,2,2,4},
    {0,5,2,5,0}, {0,2,7,2,0}, {0,0,0,2,4}, {0,0,7,0,0}, {0,0,0,0,2},
    {1,1,2,4,4}, {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,3,1,7},
    {5,5,7,1,1}, {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7},
    {7,5,7,1,7}, {0,2,0,2,0}, {0,2,0,2,4}, {1,2,4,2,1}, {0,7,0,7,0},
    {4,2,1,2,4}, {7,1,2,0,2}, {7,5,7,4,7}, {2,5,7,5,5}, {6,5,6,5,6},
    {3,4,4,4,3}, {6,5,5,5,6}, {7,4,6,4,7}, {7,4,6,4,4}, {3,4,5,5,3},
    {5,5,7,5,5}, {7,2,2,2,7}, {1,1,1,5,2}, {5,5,6,5,5}, {4,4,4,4,7},
    {5,7,7,5,5}, {5,7,7,7,5}, {2,5,5,5,2}, {6,5,6,4,4}, {2,5,5,7,3},
    {6,5,6,5,5}, {3,4,2,1,6}, {7,2,2,2,2}, {5,5,5,5,7}, {5,5,5,5,2},
    {5,5,7,7,5}, {5,5,2,5,5}, {5,5,2,2,2}, {7,1,2,4,7}, {3,2,2,2,3},
    {4,4,2,1,1}, {6,2,2,2,6}, {2,5,0,0,0}, {0,0,0,0,7}, {4,2,0,0,0},
    {0,3,5,5,3}, {4,6,5,5,6}, {0,3,4,4,3}, {1,3,5,5,3}, {0,2,5,6,3},
    {1,2,7,2,2}, {0,3,5,3,6}, {4,6,5,5,5}, {2,0,2,2,2}, {1,0,1,5,2},
    {4,5,6,5,5}, {2,2,2,2,3}, {0,7,7,5,5}, {0,6,5,5,5}, {0,2,5,5,2},
    {0,6,5,6,4}, {0,3,5,3,1}, {0,3,4,4,4}, {0,3,6,1,6}, {2,7,2,2,1},
    {0,5,5,5,3}, {0,5,5,5,2}, {0,5,5,7,5}, {0,5,2,2,5}, {0,5,5,3,6},
    {0,7,2,4,7}, {1,2,6,2,1}, {2,2,2,2,2}, {4,2,3,2,4}, {0,2,5,0,0},
};

void byok_gfx_char4x6(int x, int y, char c, bool invert) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = FONT3X5[uc - 32];
    for (int row = 0; row < 6; row++) {
        uint8_t bits = (row < 5) ? g[row] : 0;
        for (int col = 0; col < 4; col++) {
            bool on = (col < 3) ? ((bits >> (2 - col)) & 1) : false;
            byok_gfx_pixel(x + col, y + row, invert ? !on : on);
        }
    }
}

void byok_gfx_str4x6(int x, int y, const char *s, bool invert) {
    if (!s) return;
    int sw = BYOK_LCD_W;
    while (*s && x < sw) {
        byok_gfx_char4x6(x, y, *s++, invert);
        x += 4;
    }
}

void byok_gfx_str4x6_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int sw = BYOK_LCD_W, n = 0;
    while (*s && n < max_chars && x < sw) {
        byok_gfx_char4x6(x, y, *s++, invert);
        x += 4;
        n++;
    }
}

void byok_gfx_char5x7_s(int x, int y, char c, int scale, bool invert) {
    if (scale < 1) scale = 1;
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = FONT5X7_MONO[uc - 32];
    for (int row = 0; row < 7; row++) {
        uint8_t bits = (row < 6) ? g[row] : 0;
        for (int col = 0; col < 5; col++) {
            bool on = ((bits >> (4 - col)) & 1) != 0;
            bool px = invert ? !on : on;
            if (scale == 1) byok_gfx_pixel(x + col, y + row, px);
            else            byok_gfx_fill_rect(x + col * scale, y + row * scale, scale, scale, px);
        }
    }
}

void byok_gfx_str5x7_s(int x, int y, const char *s, int scale, bool invert) {
    if (!s) return;
    if (scale < 1) scale = 1;
    int sw = BYOK_LCD_W;
    while (*s && x <= sw - 5 * scale) {
        byok_gfx_char5x7_s(x, y, *s++, scale, invert);
        x += 5 * scale;
    }
}

void byok_gfx_char5x7(int x, int y, char c, bool invert) { byok_gfx_char5x7_s(x, y, c, 1, invert); }
void byok_gfx_str5x7(int x, int y, const char *s, bool invert) { byok_gfx_str5x7_s(x, y, s, 1, invert); }

void byok_gfx_char6x8(int x, int y, char c, bool invert) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = GLCD_FONT5X7[uc - 32];
    for (int col = 0; col < 6; col++) {
        uint8_t bits = (col < 5) ? g[col] : 0;
        for (int row = 0; row < 8; row++) {
            bool on = ((bits >> row) & 1) != 0;
            byok_gfx_pixel(x + col, y + row, invert ? !on : on);
        }
    }
}

void byok_gfx_str6x8(int x, int y, const char *s, bool invert) {
    if (!s) return;
    int sw = BYOK_LCD_W;
    while (*s && x < sw) {
        byok_gfx_char6x8(x, y, *s++, invert);
        x += 6;
    }
}

void byok_gfx_str6x8_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int sw = BYOK_LCD_W, n = 0;
    while (*s && n < max_chars && x < sw) {
        byok_gfx_char6x8(x, y, *s++, invert);
        x += 6;
        n++;
    }
}

void byok_gfx_char7x12_s(int x, int y, char c, int scale, bool invert) {
    if (scale < 1) scale = 1;
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = FONT7X12_BOLD[uc - 32];
    for (int row = 0; row < 12; row++) {
        uint8_t bits = g[row];
        for (int col = 0; col < 7; col++) {
            bool on = ((bits >> (7 - col)) & 1) != 0;
            bool px = invert ? !on : on;
            if (scale == 1) byok_gfx_pixel(x + col, y + row, px);
            else            byok_gfx_fill_rect(x + col * scale, y + row * scale, scale, scale, px);
        }
    }
}

void byok_gfx_str7x12_s(int x, int y, const char *s, int scale, bool invert) {
    byok_gfx_str7x12_s_max(x, y, s, BYOK_LCD_W, scale, invert);
}

void byok_gfx_str7x12_s_max(int x, int y, const char *s, int max_x, int scale, bool invert) {
    if (!s) return;
    if (scale < 1) scale = 1;
    int step = 7 * scale;
    while (*s && x + step <= max_x) {
        byok_gfx_char7x12_s(x, y, *s++, scale, invert);
        x += step;
    }
}

void byok_gfx_char7x12(int x, int y, char c, bool invert) { byok_gfx_char7x12_s(x, y, c, 1, invert); }
void byok_gfx_str7x12(int x, int y, const char *s, bool invert) { byok_gfx_str7x12_s(x, y, s, 1, invert); }
void byok_gfx_str7x12_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int sw = BYOK_LCD_W, n = 0;
    while (*s && n < max_chars && x <= sw - 7) {
        byok_gfx_char7x12(x, y, *s++, invert);
        x += 7;
        n++;
    }
}

static inline const ui5_glyph_t *ui5_lookup(char c) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    return &FONT_UI5[uc - 32];
}

int byok_gfx_ui_width_s(const char *s, int scale) {
    if (!s || !*s) return 0;
    if (scale < 1) scale = 1;
    int w = 0;
    while (*s) w += (ui5_lookup(*s++)->w + 1) * scale;
    return w - scale;
}

int byok_gfx_ui_width(const char *s) {
    return byok_gfx_ui_width_s(s, 1);
}

int byok_gfx_str_ui_s_max(int x, int y, const char *s, int max_x, int scale, bool invert) {
    if (!s) return x;
    if (scale < 1) scale = 1;
    int sw = BYOK_LCD_W;
    if (max_x > sw) max_x = sw;
    while (*s) {
        const ui5_glyph_t *g = ui5_lookup(*s++);
        if (x + g->w * scale > max_x) break;
        for (int r = 0; r < 6; r++) {
            uint8_t bits = g->rows[r];
            for (int c = 0; c < g->w; c++) {
                bool on = ((bits >> (g->w - 1 - c)) & 1) != 0;
                bool px = invert ? !on : on;
                if (invert || on) {
                    if (scale == 1) byok_gfx_pixel(x + c, y + r, px);
                    else            byok_gfx_fill_rect(x + c * scale, y + r * scale, scale, scale, px);
                }
            }
            if (invert) {
                if (scale == 1) byok_gfx_pixel(x + g->w, y + r, true);
                else            byok_gfx_fill_rect(x + g->w * scale, y + r * scale, scale, scale, true);
            }
        }
        x += (g->w + 1) * scale;
    }
    return x;
}

int byok_gfx_str_ui_s(int x, int y, const char *s, int scale, bool invert) {
    return byok_gfx_str_ui_s_max(x, y, s, BYOK_LCD_W, scale, invert);
}

int byok_gfx_str_ui_max(int x, int y, const char *s, int max_x, bool invert) {
    return byok_gfx_str_ui_s_max(x, y, s, max_x, 1, invert);
}

int byok_gfx_str_ui(int x, int y, const char *s, bool invert) {
    return byok_gfx_str_ui_s_max(x, y, s, BYOK_LCD_W, 1, invert);
}

int byok_gfx_str_ui_clip(int x, int y, const char *s,
                         int cx0, int cy0, int cx1, int cy1, bool invert) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (!s) return x;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > sw) cx1 = sw;
    if (cy1 > sh) cy1 = sh;
    if (y >= cy1 || y + 6 <= cy0) return x;
    while (*s) {
        const ui5_glyph_t *g = ui5_lookup(*s++);
        if (x >= cx1) break;
        if (x + g->w > cx0) {
            for (int r = 0; r < 6; r++) {
                int py = y + r;
                if (py < cy0 || py >= cy1) continue;
                uint8_t bits = g->rows[r];
                for (int c = 0; c < g->w; c++) {
                    int px = x + c;
                    if (px < cx0 || px >= cx1) continue;
                    bool on = ((bits >> (g->w - 1 - c)) & 1) != 0;
                    if (invert || on) byok_gfx_pixel(px, py, invert ? !on : true);
                }
                if (invert && (x + g->w) >= cx0 && (x + g->w) < cx1) {
                    byok_gfx_pixel(x + g->w, py, true);
                }
            }
        }
        x += g->w + 1;
    }
    return x;
}

// ---------- Pixel-Art Status Icons (1x and 2x) ----------

static void draw_bmp16_s(int x, int y, int w, int h, const uint16_t *rows, int scale) {
    for (int r = 0; r < h; r++) {
        uint16_t bits = rows[r];
        for (int c = 0; c < w; c++) {
            if ((bits >> (w - 1 - c)) & 1) {
                if (scale == 1) byok_gfx_pixel(x + c, y + r, true);
                else            byok_gfx_fill_rect(x + c * scale, y + r * scale, scale, scale, true);
            }
        }
    }
}

void byok_gfx_icon_wifi(int x, int y, bool connected) {
    if (connected) {
        static const uint16_t bm[7] = {0x0FE, 0x101, 0x07C, 0x082, 0x038, 0x000, 0x010};
        draw_bmp16_s(x, y, 9, 7, bm, 1);
    } else {
        static const uint16_t bm[7] = {0x1FC, 0x202, 0x0F8, 0x104, 0x075, 0x002, 0x025};
        draw_bmp16_s(x, y, 10, 7, bm, 1);
    }
}

void byok_gfx_icon_wifi_2x(int x, int y, bool connected) {
    if (connected) {
        static const uint16_t bm[7] = {0x0FE, 0x101, 0x07C, 0x082, 0x038, 0x000, 0x010};
        draw_bmp16_s(x, y, 9, 7, bm, 2);
    } else {
        static const uint16_t bm[7] = {0x1FC, 0x202, 0x0F8, 0x104, 0x075, 0x002, 0x025};
        draw_bmp16_s(x, y, 10, 7, bm, 2);
    }
}

void byok_gfx_icon_bt(int x, int y, bool connected) {
    if (connected) {
        static const uint16_t bm[7] = {0x010, 0x018, 0x054, 0x139, 0x054, 0x018, 0x010};
        draw_bmp16_s(x, y, 9, 7, bm, 1);
    } else {
        static const uint16_t bm[7] = {0x040, 0x060, 0x150, 0x0E0, 0x155, 0x062, 0x045};
        draw_bmp16_s(x, y, 9, 7, bm, 1);
    }
}

void byok_gfx_icon_bt_2x(int x, int y, bool connected) {
    if (connected) {
        static const uint16_t bm[7] = {0x010, 0x018, 0x054, 0x139, 0x054, 0x018, 0x010};
        draw_bmp16_s(x, y, 9, 7, bm, 2);
    } else {
        static const uint16_t bm[7] = {0x040, 0x060, 0x150, 0x0E0, 0x155, 0x062, 0x045};
        draw_bmp16_s(x, y, 9, 7, bm, 2);
    }
}

void byok_gfx_icon_battery(int x, int y, int pct, bool charging) {
    if (charging) {
        static const uint16_t bolt[7] = {0x3, 0x6, 0xF, 0x3, 0x6, 0x4, 0x0};
        draw_bmp16_s(x - 5, y, 4, 7, bolt, 1);
    }
    byok_gfx_rect(x, y, 13, 7, true);
    byok_gfx_fill_rect(x + 13, y + 2, 2, 3, true);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fw = (pct * 9 + 50) / 100;
    if (fw > 9) fw = 9;
    if (fw > 0) byok_gfx_fill_rect(x + 2, y + 2, fw, 3, true);
}

void byok_gfx_icon_battery_2x(int x, int y, int pct, bool charging) {
    if (charging) {
        static const uint16_t bolt[7] = {0x3, 0x6, 0xF, 0x3, 0x6, 0x4, 0x0};
        draw_bmp16_s(x - 10, y, 4, 7, bolt, 2);
    }
    byok_gfx_rect(x, y, 26, 14, true);
    byok_gfx_rect(x + 1, y + 1, 24, 12, true);
    byok_gfx_fill_rect(x + 26, y + 4, 4, 6, true);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fw = (pct * 18 + 50) / 100;
    if (fw > 18) fw = 18;
    if (fw > 0) byok_gfx_fill_rect(x + 4, y + 4, fw, 6, true);
}

void byok_gfx_draw_status_icons(int right_x, int y, bool wifi, bool bt, int batt_pct, bool charging) {
    int x = right_x;
    if (batt_pct >= 0) {
        if (batt_pct > 100) batt_pct = 100;
        char pbuf[16];
        snprintf(pbuf, sizeof(pbuf), "%d%%", batt_pct);
        int pw = byok_gfx_ui_width(pbuf);
        x -= pw;
        byok_gfx_str_ui(x, y + 1, pbuf, false);
        x -= 3;
    } else if (charging) {
        int pw = byok_gfx_ui_width("CHG");
        x -= pw;
        byok_gfx_str_ui(x, y + 1, "CHG", false);
        x -= 3;
    }
    x -= 15;
    byok_gfx_icon_battery(x, y, batt_pct >= 0 ? batt_pct : (charging ? 60 : 0), charging);
    if (charging) x -= 5;
    x -= (4 + 9);
    byok_gfx_icon_bt(x, y, bt);
    int ww = wifi ? 9 : 10;
    x -= (4 + ww);
    byok_gfx_icon_wifi(x, y, wifi);
}

void byok_gfx_draw_status_icons_2x(int right_x, int y, bool wifi, bool bt, int batt_pct, bool charging) {
    int x = right_x;
    if (batt_pct >= 0) {
        if (batt_pct > 100) batt_pct = 100;
        char pbuf[16];
        snprintf(pbuf, sizeof(pbuf), "%d%%", batt_pct);
        int pw = byok_gfx_ui_width_s(pbuf, 2);
        x -= pw;
        byok_gfx_str_ui_s(x, y + 1, pbuf, 2, false);
        x -= 8;
    } else if (charging) {
        int pw = byok_gfx_ui_width_s("CHG", 2);
        x -= pw;
        byok_gfx_str_ui_s(x, y + 1, "CHG", 2, false);
        x -= 8;
    }
    x -= 30;
    byok_gfx_icon_battery_2x(x, y, batt_pct >= 0 ? batt_pct : (charging ? 60 : 0), charging);
    if (charging) x -= 12;
    x -= (10 + 18);
    byok_gfx_icon_bt_2x(x, y, bt);
    int ww = wifi ? 18 : 20;
    x -= (10 + ww);
    byok_gfx_icon_wifi_2x(x, y, wifi);
}

void byok_gfx_statusbar(const char *left, const char *right) {
    int sw = BYOK_LCD_W;
    byok_gfx_fill_rect(0, 0, sw, 36, false);
    if (left) byok_gfx_str_ui_s_max(16, 12, left, sw - 16, 2, false);
    if (right) {
        int rx = sw - byok_gfx_ui_width_s(right, 2) - 16;
        if (rx < 16) rx = 16;
        byok_gfx_str_ui_s(rx, 12, right, 2, false);
    }
    byok_gfx_fill_rect(0, 36, sw, 2, true);
}

void byok_gfx_statusbar_icons(const char *left, bool wifi, bool bt, int batt_pct, bool charging) {
    int sw = BYOK_LCD_W;
    byok_gfx_fill_rect(0, 0, sw, 36, false);
    if (left) byok_gfx_str_ui_s_max(16, 12, left, sw - 180, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 14, 11, wifi, bt, batt_pct, charging);
    byok_gfx_fill_rect(0, 36, sw, 2, true);
}

void byok_gfx_progress(int x, int y, int w, int h, int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    byok_gfx_fill_rect(x, y, w, h, false);
    byok_gfx_rect(x, y, w, h, true);
    byok_gfx_rect(x + 1, y + 1, w - 2, h - 2, true);
    int inner_w = w - 8;
    int fill_w = (inner_w * pct) / 100;
    if (fill_w > 0 && h > 8) {
        byok_gfx_fill_rect(x + 4, y + 4, fill_w, h - 8, true);
    }
}

void byok_gfx_scrollbar_f(int x, int y, int h, float total, float visible, float scroll_pos) {
    if (total <= visible || visible <= 0.0f || h < 16) return;
    for (int py = y; py < y + h; py += 4) {
        byok_gfx_fill_rect(x + 2, py, 2, 2, true);
    }
    int thumb_h = (int)((h * visible) / total + 0.5f);
    if (thumb_h < 24) thumb_h = 24;
    if (thumb_h > h - 4) thumb_h = h - 4;
    float max_scroll = total - visible;
    if (scroll_pos < 0.0f) scroll_pos = 0.0f;
    if (scroll_pos > max_scroll) scroll_pos = max_scroll;
    int thumb_y = y + (int)(((float)(h - thumb_h) * scroll_pos) / max_scroll + 0.5f);
    byok_gfx_fill_rect(x, thumb_y, 6, thumb_h, true);
}

void byok_gfx_scrollbar(int x, int y, int h, int total, int visible, int scroll) {
    byok_gfx_scrollbar_f(x, y, h, (float)total, (float)visible, (float)scroll);
}

// Crisp single-flush E-Ink centered dialog toast (no multi-frame flash!)
void byok_gfx_toast(const char *title, const char *line1, const char *line2) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int w = sw - 64;
    if (w > 416) w = 416;
    int h = 152;
    int x = (sw - w) / 2;
    int y = (sh - h) / 2;

    // Drop shadow + crisp 2px border
    byok_gfx_fill_rect(x + 6, y + 6, w, h, true);
    byok_gfx_fill_rect(x, y, w, h, false);
    byok_gfx_rect(x, y, w, h, true);
    byok_gfx_rect(x + 1, y + 1, w - 2, h - 2, true);

    // Inverted Metro header band
    byok_gfx_fill_rect(x + 2, y + 2, w - 4, 38, true);
    if (title) byok_gfx_str_ui_s_max(x + 18, y + 15, title, x + w - 18, 2, true);
    if (line1) byok_gfx_str7x12_s_max(x + 18, y + 58, line1, x + w - 18, 2, false);
    if (line2 && line2[0]) byok_gfx_str_ui_s_max(x + 18, y + 104, line2, x + w - 18, 2, false);
    byok_lcd_flush();
}
