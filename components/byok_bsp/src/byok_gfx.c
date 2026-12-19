#include "byok_bsp.h"
#include "font5x7_mono.h"
#include "font7x12_bold.h"
#include "font_ui5.h"
#include "glcdfont_5x7.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

void byok_gfx_clear(bool white) {
    byok_lcd_clear(white);
}

void byok_gfx_pixel(int x, int y, bool ink) {
    if (x < 0 || x >= BYOK_LCD_W || y < 0 || y >= BYOK_LCD_H) return;
    uint8_t *fb = byok_lcd_framebuffer();
    int idx = y * BYOK_LCD_STRIDE + (x >> 3);
    uint8_t mask = (uint8_t)(0x80u >> (x & 7));
    if (ink) fb[idx] |= mask;
    else     fb[idx] &= (uint8_t)~mask;
}

void byok_gfx_hline(int x, int y, int w, bool ink) {
    if (y < 0 || y >= BYOK_LCD_H || w <= 0) return;
    for (int i = 0; i < w; i++) byok_gfx_pixel(x + i, y, ink);
}

void byok_gfx_vline(int x, int y, int h, bool ink) {
    if (x < 0 || x >= BYOK_LCD_W || h <= 0) return;
    for (int i = 0; i < h; i++) byok_gfx_pixel(x, y + i, ink);
}

void byok_gfx_rect(int x, int y, int w, int h, bool ink) {
    if (w <= 0 || h <= 0) return;
    byok_gfx_hline(x, y, w, ink);
    byok_gfx_hline(x, y + h - 1, w, ink);
    byok_gfx_vline(x, y, h, ink);
    byok_gfx_vline(x + w - 1, y, h, ink);
}

void byok_gfx_fill_rect(int x, int y, int w, int h, bool ink) {
    for (int j = 0; j < h; j++) byok_gfx_hline(x, y + j, w, ink);
}

void byok_gfx_invert_rect(int x, int y, int w, int h) {
    uint8_t *fb = byok_lcd_framebuffer();
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if (py < 0 || py >= BYOK_LCD_H) continue;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            if (px < 0 || px >= BYOK_LCD_W) continue;
            fb[py * BYOK_LCD_STRIDE + (px >> 3)] ^= (uint8_t)(0x80u >> (px & 7));
        }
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
    if (w <= 0 || h <= 0) return;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > BYOK_LCD_W) cx1 = BYOK_LCD_W;
    if (cy1 > BYOK_LCD_H) cy1 = BYOK_LCD_H;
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
            fb[py * BYOK_LCD_STRIDE + (px >> 3)] ^= (uint8_t)(0x80u >> (px & 7));
        }
    }
}

void byok_gfx_invert_round_rect(int x, int y, int w, int h, int r) {
    byok_gfx_invert_round_rect_clip(x, y, w, h, r, 0, 0, BYOK_LCD_W, BYOK_LCD_H);
}

// ---------------------------------------------------------------------------
// Crisp 3x5 glyph table (rendered in 4x6 cell -> 60 cols x 13 rows on 240x80)
// Each glyph is 5 rows of 3 bits (MSB = bit 2 = left pixel)
// ---------------------------------------------------------------------------
static const uint8_t FONT3X5[95][5] = {
    {0,0,0,0,0}, // ' ' 32
    {2,2,2,0,2}, // '!' 33
    {5,5,0,0,0}, // '"' 34
    {5,7,5,7,5}, // '#' 35
    {3,6,2,3,6}, // '$' 36
    {5,1,2,4,5}, // '%' 37
    {2,5,2,5,3}, // '&' 38
    {2,2,0,0,0}, // ''' 39
    {1,2,2,2,1}, // '(' 40
    {4,2,2,2,4}, // ')' 41
    {0,5,2,5,0}, // '*' 42
    {0,2,7,2,0}, // '+' 43
    {0,0,0,2,4}, // ',' 44
    {0,0,7,0,0}, // '-' 45
    {0,0,0,0,2}, // '.' 46
    {1,1,2,4,4}, // '/' 47
    {7,5,5,5,7}, // '0' 48
    {2,6,2,2,7}, // '1' 49
    {7,1,7,4,7}, // '2' 50
    {7,1,3,1,7}, // '3' 51
    {5,5,7,1,1}, // '4' 52
    {7,4,7,1,7}, // '5' 53
    {7,4,7,5,7}, // '6' 54
    {7,1,2,2,2}, // '7' 55
    {7,5,7,5,7}, // '8' 56
    {7,5,7,1,7}, // '9' 57
    {0,2,0,2,0}, // ':' 58
    {0,2,0,2,4}, // ';' 59
    {1,2,4,2,1}, // '<' 60
    {0,7,0,7,0}, // '=' 61
    {4,2,1,2,4}, // '>' 62
    {7,1,2,0,2}, // '?' 63
    {7,5,7,4,7}, // '@' 64
    {2,5,7,5,5}, // 'A' 65
    {6,5,6,5,6}, // 'B' 66
    {3,4,4,4,3}, // 'C' 67
    {6,5,5,5,6}, // 'D' 68
    {7,4,6,4,7}, // 'E' 69
    {7,4,6,4,4}, // 'F' 70
    {3,4,5,5,3}, // 'G' 71
    {5,5,7,5,5}, // 'H' 72
    {7,2,2,2,7}, // 'I' 73
    {1,1,1,5,2}, // 'J' 74
    {5,5,6,5,5}, // 'K' 75
    {4,4,4,4,7}, // 'L' 76
    {5,7,7,5,5}, // 'M' 77
    {5,7,7,7,5}, // 'N' 78
    {2,5,5,5,2}, // 'O' 79
    {6,5,6,4,4}, // 'P' 80
    {2,5,5,7,3}, // 'Q' 81
    {6,5,6,5,5}, // 'R' 82
    {3,4,2,1,6}, // 'S' 83
    {7,2,2,2,2}, // 'T' 84
    {5,5,5,5,7}, // 'U' 85
    {5,5,5,5,2}, // 'V' 86
    {5,5,7,7,5}, // 'W' 87
    {5,5,2,5,5}, // 'X' 88
    {5,5,2,2,2}, // 'Y' 89
    {7,1,2,4,7}, // 'Z' 90
    {3,2,2,2,3}, // '[' 91
    {4,4,2,1,1}, // '\' 92
    {6,2,2,2,6}, // ']' 93
    {2,5,0,0,0}, // '^' 94
    {0,0,0,0,7}, // '_' 95
    {4,2,0,0,0}, // '`' 96
    {0,3,5,5,3}, // 'a' 97
    {4,6,5,5,6}, // 'b' 98
    {0,3,4,4,3}, // 'c' 99
    {1,3,5,5,3}, // 'd' 100
    {0,2,5,6,3}, // 'e' 101
    {1,2,7,2,2}, // 'f' 102
    {0,3,5,3,6}, // 'g' 103
    {4,6,5,5,5}, // 'h' 104
    {2,0,2,2,2}, // 'i' 105
    {1,0,1,5,2}, // 'j' 106
    {4,5,6,5,5}, // 'k' 107
    {2,2,2,2,3}, // 'l' 108
    {0,7,7,5,5}, // 'm' 109
    {0,6,5,5,5}, // 'n' 110
    {0,2,5,5,2}, // 'o' 111
    {0,6,5,6,4}, // 'p' 112
    {0,3,5,3,1}, // 'q' 113
    {0,3,4,4,4}, // 'r' 114
    {0,3,6,1,6}, // 's' 115
    {2,7,2,2,1}, // 't' 116
    {0,5,5,5,3}, // 'u' 117
    {0,5,5,5,2}, // 'v' 118
    {0,5,5,7,5}, // 'w' 119
    {0,5,2,2,5}, // 'x' 120
    {0,5,5,3,6}, // 'y' 121
    {0,7,2,4,7}, // 'z' 122
    {1,2,6,2,1}, // '{' 123
    {2,2,2,2,2}, // '|' 124
    {4,2,3,2,4}, // '}' 125
    {0,2,5,0,0}, // '~' 126
};

// 5x7 glcdfont (same as OYOBYOK) is loaded from glcdfont_5x7.h (GLCD_FONT5X7)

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
    while (*s && x < BYOK_LCD_W) {
        byok_gfx_char4x6(x, y, *s++, invert);
        x += 4;
    }
}

void byok_gfx_str4x6_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int n = 0;
    while (*s && n < max_chars && x < BYOK_LCD_W) {
        byok_gfx_char4x6(x, y, *s++, invert);
        x += 4;
        n++;
    }
}

void byok_gfx_char5x7(int x, int y, char c, bool invert) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = FONT5X7_MONO[uc - 32];
    for (int row = 0; row < 7; row++) {
        uint8_t bits = (row < 6) ? g[row] : 0;
        for (int col = 0; col < 5; col++) {
            bool on = ((bits >> (4 - col)) & 1) != 0;
            byok_gfx_pixel(x + col, y + row, invert ? !on : on);
        }
    }
}

void byok_gfx_str5x7(int x, int y, const char *s, bool invert) {
    if (!s) return;
    while (*s && x <= BYOK_LCD_W - 5) {
        byok_gfx_char5x7(x, y, *s++, invert);
        x += 5;
    }
}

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
    while (*s && x < BYOK_LCD_W) {
        byok_gfx_char6x8(x, y, *s++, invert);
        x += 6;
    }
}

void byok_gfx_str6x8_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int n = 0;
    while (*s && n < max_chars && x < BYOK_LCD_W) {
        byok_gfx_char6x8(x, y, *s++, invert);
        x += 6;
        n++;
    }
}

void byok_gfx_char7x12(int x, int y, char c, bool invert) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *g = FONT7X12_BOLD[uc - 32];
    for (int row = 0; row < 12; row++) {
        uint8_t bits = g[row];
        for (int col = 0; col < 7; col++) {
            bool on = ((bits >> (7 - col)) & 1) != 0;
            byok_gfx_pixel(x + col, y + row, invert ? !on : on);
        }
    }
}

void byok_gfx_str7x12(int x, int y, const char *s, bool invert) {
    if (!s) return;
    while (*s && x <= BYOK_LCD_W - 7) {
        byok_gfx_char7x12(x, y, *s++, invert);
        x += 7;
    }
}

void byok_gfx_str7x12_n(int x, int y, const char *s, int max_chars, bool invert) {
    if (!s) return;
    int n = 0;
    while (*s && n < max_chars && x <= BYOK_LCD_W - 7) {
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

int byok_gfx_ui_width(const char *s) {
    if (!s || !*s) return 0;
    int w = 0;
    while (*s) {
        w += ui5_lookup(*s++)->w + 1;
    }
    return w - 1;
}

int byok_gfx_str_ui_max(int x, int y, const char *s, int max_x, bool invert) {
    if (!s) return x;
    if (max_x > BYOK_LCD_W) max_x = BYOK_LCD_W;
    while (*s) {
        const ui5_glyph_t *g = ui5_lookup(*s++);
        if (x + g->w > max_x) break;
        for (int r = 0; r < 6; r++) {
            uint8_t bits = g->rows[r];
            for (int c = 0; c < g->w; c++) {
                bool on = ((bits >> (g->w - 1 - c)) & 1) != 0;
                byok_gfx_pixel(x + c, y + r, invert ? !on : on);
            }
            if (invert) byok_gfx_pixel(x + g->w, y + r, true);
        }
        x += g->w + 1;
    }
    return x;
}

int byok_gfx_str_ui(int x, int y, const char *s, bool invert) {
    return byok_gfx_str_ui_max(x, y, s, BYOK_LCD_W, invert);
}

int byok_gfx_str_ui_clip(int x, int y, const char *s,
                         int cx0, int cy0, int cx1, int cy1, bool invert) {
    if (!s) return x;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > BYOK_LCD_W) cx1 = BYOK_LCD_W;
    if (cy1 > BYOK_LCD_H) cy1 = BYOK_LCD_H;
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

static void draw_bmp16(int x, int y, int w, int h, const uint16_t *rows) {
    for (int r = 0; r < h; r++) {
        uint16_t bits = rows[r];
        for (int c = 0; c < w; c++) {
            if ((bits >> (w - 1 - c)) & 1) {
                byok_gfx_pixel(x + c, y + r, true);
            }
        }
    }
}

void byok_gfx_icon_wifi(int x, int y, bool connected) {
    if (connected) {
        // 9x7 crisp 3-arc Wi-Fi fan
        static const uint16_t bm[7] = {0x0FE, 0x101, 0x07C, 0x082, 0x038, 0x000, 0x010};
        draw_bmp16(x, y, 9, 7, bm);
    } else {
        // 10x7 Wi-Fi fan with clean corner 'x'
        static const uint16_t bm[7] = {0x1FC, 0x202, 0x0F8, 0x104, 0x075, 0x002, 0x025};
        draw_bmp16(x, y, 10, 7, bm);
    }
}

void byok_gfx_icon_bt(int x, int y, bool connected) {
    if (connected) {
        // 9x7 classic Bluetooth rune with active side dots (•ᛒ•)
        static const uint16_t bm[7] = {0x010, 0x018, 0x054, 0x139, 0x054, 0x018, 0x010};
        draw_bmp16(x, y, 9, 7, bm);
    } else {
        // 9x7 Bluetooth rune with clean corner 'x'
        static const uint16_t bm[7] = {0x040, 0x060, 0x150, 0x0E0, 0x155, 0x062, 0x045};
        draw_bmp16(x, y, 9, 7, bm);
    }
}

void byok_gfx_icon_battery(int x, int y, int pct, bool charging) {
    // Optional 4x7 charging bolt to the left (caller reserves 5px when charging)
    if (charging) {
        static const uint16_t bolt[7] = {0x3, 0x6, 0xF, 0x3, 0x6, 0x4, 0x0};
        draw_bmp16(x - 5, y, 4, 7, bolt);
    }
    // 13x7 battery body + 2x3 positive terminal nub = 15x7
    byok_gfx_rect(x, y, 13, 7, true);
    byok_gfx_fill_rect(x + 13, y + 2, 2, 3, true);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fw = (pct * 9 + 50) / 100;
    if (fw > 9) fw = 9;
    if (fw > 0) {
        byok_gfx_fill_rect(x + 2, y + 2, fw, 3, true);
    }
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
        const char *clbl = "CHG";
        int pw = byok_gfx_ui_width(clbl);
        x -= pw;
        byok_gfx_str_ui(x, y + 1, clbl, false);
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

void byok_gfx_statusbar(const char *left, const char *right) {
    // Sleek compact TomatOS header bar + thin 1px rule
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 10, false);
    if (left) byok_gfx_str_ui_max(4, 2, left, BYOK_LCD_W - 4, false);
    if (right) {
        int rx = BYOK_LCD_W - byok_gfx_ui_width(right) - 4;
        if (rx < 0) rx = 0;
        byok_gfx_str_ui(rx, 2, right, false);
    }
    byok_gfx_hline(0, 10, BYOK_LCD_W, true);
}

void byok_gfx_statusbar_icons(const char *left, bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 10, false);
    if (left) byok_gfx_str_ui_max(4, 2, left, 145, false);
    byok_gfx_draw_status_icons(BYOK_LCD_W - 4, 1, wifi, bt, batt_pct, charging);
    byok_gfx_hline(0, 10, BYOK_LCD_W, true);
}

void byok_gfx_progress(int x, int y, int w, int h, int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    byok_gfx_fill_rect(x, y, w, h, false);
    byok_gfx_rect(x, y, w, h, true);
    int inner_w = w - 4;
    int fill_w = (inner_w * pct) / 100;
    if (fill_w > 0 && h > 4) {
        byok_gfx_fill_rect(x + 2, y + 2, fill_w, h - 4, true);
    }
}

void byok_gfx_scrollbar_f(int x, int y, int h, float total, float visible, float scroll_pos) {
    if (total <= visible || visible <= 0.0f || h < 8) return;
    // Subtle 1px dotted vertical track at x+1
    for (int py = y; py < y + h; py += 2) {
        byok_gfx_pixel(x + 1, py, true);
    }
    // Solid 3px proportional thumb at x..x+2 with smooth sub-item positioning
    int thumb_h = (int)((h * visible) / total + 0.5f);
    if (thumb_h < 6) thumb_h = 6;
    if (thumb_h > h - 2) thumb_h = h - 2;
    float max_scroll = total - visible;
    if (scroll_pos < 0.0f) scroll_pos = 0.0f;
    if (scroll_pos > max_scroll) scroll_pos = max_scroll;
    int thumb_y = y + (int)(((float)(h - thumb_h) * scroll_pos) / max_scroll + 0.5f);
    byok_gfx_fill_round_rect(x, thumb_y, 3, thumb_h, 1, true);
}

void byok_gfx_scrollbar(int x, int y, int h, int total, int visible, int scroll) {
    byok_gfx_scrollbar_f(x, y, h, (float)total, (float)visible, (float)scroll);
}

void byok_gfx_toast(const char *title, const char *line1, const char *line2) {
    // Elastic OLED_UI-style rounded popup expanding smoothly from screen center
    static const int steps[3][2] = {{96, 22}, {172, 42}, {216, 52}};
    for (int s = 0; s < 3; s++) {
        int w = steps[s][0];
        int h = steps[s][1];
        int x = (BYOK_LCD_W - w) / 2;
        int y = (BYOK_LCD_H - h) / 2;
        // Clean 1px white halo + rounded black frame
        byok_gfx_fill_round_rect(x - 1, y - 1, w + 2, h + 2, 2, false);
        byok_gfx_round_rect(x, y, w, h, 2, true);
        if (s == 2) {
            if (title) byok_gfx_str_ui_max(x + 6, y + 5, title, x + w - 6, false);
            byok_gfx_hline(x + 4, y + 14, w - 8, true);
            if (line1) byok_gfx_str_ui_max(x + 6, y + 20, line1, x + w - 6, false);
            if (line2) byok_gfx_str_ui_max(x + 6, y + 32, line2, x + w - 6, false);
        }
        byok_lcd_flush();
        if (s < 2) vTaskDelay(pdMS_TO_TICKS(14));
    }
}
