#pragma once

// Windows Phone 7 / Zune Metro UI Engine for TomatOS (240x80 monochrome LCD)
// Design language:
//  - Typography-first: 17px sleek light Pivot headers + 50% checkerboard dimmed peeking tabs
//  - Zero rounded pills / zero chrome: sharp 0px-radius Live Tiles & 3px vertical left accent bars
//  - Classic two-line WP7 list rhythm: 12px clean lowercase title + crisp subtext underneath
//  - Hardware Dark / Light theme toggle right in system -> theme

#include "byok_bsp.h"
#include "metro_fonts.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <ctype.h>
#include <string.h>

// ---------- Typography Helpers ----------

static inline int metro_pivot_width(const char *s) {
    if (!s) return 0;
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c < 32 || c > 126) c = '?';
        w += METRO_PIVOT_FONT[c - 32].adv;
    }
    return w;
}

static inline int metro_item_width(const char *s) {
    if (!s) return 0;
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c < 32 || c > 126) c = '?';
        w += METRO_ITEM_FONT[c - 32].adv;
    }
    return w;
}

static inline void metro_pivot_str_clip(int x, int y, const char *s,
                                        int cx0, int cy0, int cx1, int cy1,
                                        bool dimmed) {
    if (!s) return;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > BYOK_LCD_W) cx1 = BYOK_LCD_W;
    if (cy1 > BYOK_LCD_H) cy1 = BYOK_LCD_H;
    int cx = x;
    while (*s) {
        unsigned char uc = (unsigned char)*s++;
        if (uc < 32 || uc > 126) uc = '?';
        const metro_pivot_glyph_t *g = &METRO_PIVOT_FONT[uc - 32];
        if (cx >= cx1) break;
        if (cx + g->w + 1 > cx0) {
            for (int r = 0; r < METRO_PIVOT_H; r++) {
                int py = y + r;
                if (py < cy0 || py >= cy1) continue;
                uint16_t bits = g->rows[r];
                if (!bits) continue;
                for (int c = 0; c < g->w; c++) {
                    if ((bits >> (15 - c)) & 1) {
                        int px = cx + c;
                        if (px >= cx0 && px < cx1) {
                            if (!dimmed || (((px + py) & 1) == 0)) {
                                byok_gfx_pixel(px, py, true);
                            } else if (c + 1 < 16 && !((bits >> (14 - c)) & 1) && (r & 1) == 0) {
                                // Smooth diagonal halftone continuity on thin strokes
                                if (px + 1 < cx1 && (((px + 1 + py) & 1) == 0)) {
                                    byok_gfx_pixel(px + 1, py, true);
                                }
                            }
                        }
                    }
                }
            }
        }
        cx += g->adv;
    }
}

static inline int metro_item_str_clip(int x, int y, const char *s,
                                      int cx0, int cy0, int cx1, int cy1,
                                      bool bold, bool invert) {
    if (!s) return x;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > BYOK_LCD_W) cx1 = BYOK_LCD_W;
    if (cy1 > BYOK_LCD_H) cy1 = BYOK_LCD_H;
    int cx = x;
    while (*s) {
        unsigned char uc = (unsigned char)*s++;
        if (uc < 32 || uc > 126) uc = '?';
        const metro_item_glyph_t *g = &METRO_ITEM_FONT[uc - 32];
        if (cx >= cx1) break;
        if (cx + g->w + 1 > cx0) {
            for (int r = 0; r < METRO_ITEM_H; r++) {
                int py = y + r;
                if (py < cy0 || py >= cy1) continue;
                uint16_t bits = g->rows[r];
                if (!bits) continue;
                for (int c = 0; c < g->w; c++) {
                    if ((bits >> (15 - c)) & 1) {
                        int px = cx + c;
                        if (px >= cx0 && px < cx1) byok_gfx_pixel(px, py, !invert);
                        if (bold && px + 1 >= cx0 && px + 1 < cx1) byok_gfx_pixel(px + 1, py, !invert);
                    }
                }
            }
        }
        cx += g->adv;
    }
    return cx;
}

static inline void metro_to_lower(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    size_t i = 0;
    if (src) {
        for (; src[i] && i + 1 < dst_sz; i++) {
            dst[i] = (char)tolower((unsigned char)src[i]);
        }
    }
    dst[i] = '\0';
}

// ---------- Top Eyebrow + Pivot Panorama Header ----------

static inline void metro_draw_eyebrow(const char *eyebrow_caps,
                                      bool wifi, bool bt, int batt_pct, bool charging) {
    if (eyebrow_caps) byok_gfx_str4x6(6, 1, eyebrow_caps, false);
    byok_gfx_draw_status_icons(BYOK_LCD_W - 4, 0, wifi, bt, batt_pct, charging);
}

// Draws classic WP7 Pivot header row: active tab solid + next tabs peeking in 50% dimmed gray
// slide_px: horizontal parallax offset during pivot transition (0 when settled)
static inline void metro_draw_pivot_row(const char *const *tabs, int tab_count,
                                        int active_idx, int slide_px) {
    const int gap = 14;
    int x = 6 + slide_px;

    // If sliding in from right (slide_px > 0), also show previous tab exiting smoothly on the left!
    if (slide_px > 2 && tab_count > 1) {
        int prev_idx = (active_idx + tab_count - 1) % tab_count;
        int pw = metro_pivot_width(tabs[prev_idx]);
        metro_pivot_str_clip(x - gap - pw, 8, tabs[prev_idx], 0, 8, BYOK_LCD_W, 25, true);
    }

    for (int k = 0; k < tab_count; k++) {
        int idx = (active_idx + k) % tab_count;
        bool dimmed = (k > 0);
        metro_pivot_str_clip(x, 8, tabs[idx], 0, 8, BYOK_LCD_W, 25, dimmed);
        x += metro_pivot_width(tabs[idx]) + gap;
        if (x >= BYOK_LCD_W + 4) break;
    }
}

// Single-title Metro subpage header (e.g. SETTINGS / wi-fi, ABOUT / device)
static inline void metro_draw_sub_header(const char *eyebrow_caps, const char *title_lower,
                                         const char *peek_lower, int slide_px,
                                         bool wifi, bool bt, int batt_pct, bool charging) {
    metro_draw_eyebrow(eyebrow_caps, wifi, bt, batt_pct, charging);
    int x = 6 + slide_px;
    metro_pivot_str_clip(x, 8, title_lower, 0, 8, BYOK_LCD_W, 25, false);
    if (peek_lower && peek_lower[0]) {
        x += metro_pivot_width(title_lower) + 14;
        metro_pivot_str_clip(x, 8, peek_lower, 0, 8, BYOK_LCD_W, 25, true);
    }
}

// ---------- Sharp 0px-Radius Metro Scrollbar ----------

static inline void metro_scrollbar(int x, int y, int h, float total, float visible, float scroll_pos) {
    if (total <= visible || visible <= 0.0f || h < 8) return;
    int th = (int)((h * visible) / total + 0.5f);
    if (th < 6) th = 6;
    if (th > h) th = h;
    float max_s = total - visible;
    if (scroll_pos < 0.0f) scroll_pos = 0.0f;
    if (scroll_pos > max_s) scroll_pos = max_s;
    int ty = y + (int)(((float)(h - th) * scroll_pos) / max_s + 0.5f);
    // Razor-sharp 2px flat Metro thumb (zero rounding, no track clutter)
    byok_gfx_fill_rect(x, ty, 2, th, true);
}

// ---------- Metro Two-Line List Row (Exact WP7 Settings Rhythm) ----------

static inline void metro_draw_two_line_item(int y, int sx,
                                            const char *title_lower, const char *subtext,
                                            const char *right_badge,
                                            bool selected, int clip_y0, int clip_y1) {
    if (y + 20 < clip_y0 || y > clip_y1) return;
    int tx = (selected ? 10 : 7) + sx;
    int max_x = 233;
    if (right_badge && right_badge[0]) {
        int bw = byok_gfx_ui_width(right_badge);
        int bx = 234 - bw;
        if (selected) {
            // Crisp sharp 0px-radius badge on selected row
            int rx0 = bx - 3, ry0 = y + 2;
            if (ry0 >= clip_y0 && ry0 + 9 <= clip_y1) {
                byok_gfx_fill_rect(rx0 + sx, ry0, bw + 5, 9, true);
                byok_gfx_str_ui_clip(bx + sx, ry0 + 2, right_badge, rx0 + sx, clip_y0, 236, clip_y1, true);
            }
        } else {
            byok_gfx_str_ui_clip(bx + sx, y + 4, right_badge, bx - 2, clip_y0, 236, clip_y1, false);
        }
        max_x = bx - 8;
    }

    metro_item_str_clip(tx, y, title_lower, 6, clip_y0, max_x, clip_y1, false, false);
    if (subtext && subtext[0]) {
        byok_gfx_str_ui_clip(tx, y + 12, subtext, 6, clip_y0, 233, clip_y1, false);
    }
}

// Smooth animated razor-sharp 3px left Metro accent bar
static inline void metro_draw_accent_bar(int y, int h, int sx, int clip_y0, int clip_y1) {
    int y0 = y, y1 = y + h;
    if (y0 < clip_y0) y0 = clip_y0;
    if (y1 > clip_y1) y1 = clip_y1;
    if (y1 > y0) {
        int x = 2 + sx;
        if (x >= 0 && x + 3 <= BYOK_LCD_W) {
            byok_gfx_fill_rect(x, y0, 3, y1 - y0, true);
        }
    }
}

// ---------- Minimalist 11x11 Windows Phone Metro Live Tile Icons ----------

typedef enum {
    METRO_ICON_APPS = 0,
    METRO_ICON_SSH,
    METRO_ICON_CLOCK,
    METRO_ICON_FILES,
    METRO_ICON_WIFI_SCAN,
    METRO_ICON_DISK,
    METRO_ICON_RADAR,
    METRO_ICON_STOCK,
    METRO_ICON_ORIGIN,
    METRO_ICON_NET,
    METRO_ICON_SETTINGS,
    METRO_ICON_POWER,
} metro_icon_t;

static inline void metro_draw_icon11(int x, int y, metro_icon_t icon, bool inv) {
    // 11x11 sharp geometric Metro glyph bitmaps (MSB = left bit 10)
    static const uint16_t BM[12][11] = {
        // APPS (classic Windows 2x2 tile grid!)
        {0x000,0x3CE,0x3CE,0x3CE,0x3CE,0x000,0x3CE,0x3CE,0x3CE,0x3CE,0x000},
        // SSH (>_)
        {0x000,0x400,0x200,0x100,0x080,0x100,0x200,0x400,0x03F,0x03F,0x000},
        // CLOCK (minimal circle + hands)
        {0x0F8,0x306,0x401,0x421,0x421,0x439,0x401,0x401,0x306,0x0F8,0x000},
        // FILES (clean flat folder)
        {0x000,0x780,0x440,0x7FF,0x401,0x401,0x401,0x401,0x7FF,0x000,0x000},
        // WIFI_SCAN (channel waves)
        {0x000,0x000,0x020,0x020,0x0A8,0x0A8,0x2A2,0x2AA,0x7FF,0x000,0x000},
        // DISK (USB trident/plug)
        {0x020,0x070,0x020,0x228,0x224,0x124,0x0A8,0x070,0x020,0x070,0x070},
        // RADAR (concentric scope + sweep)
        {0x0F8,0x306,0x421,0x421,0x439,0x7FF,0x421,0x421,0x306,0x0F8,0x000},
        // STOCK (rising K-line / trend arrow)
        {0x000,0x007,0x003,0x005,0x048,0x0B0,0x100,0x200,0x400,0x7FF,0x000},
        // ORIGIN (minimal typewriter/keyboard)
        {0x000,0x7FF,0x401,0x555,0x401,0x555,0x401,0x4F9,0x7FF,0x000,0x000},
        // NET (Wi-Fi fan)
        {0x000,0x1FC,0x603,0x0F8,0x306,0x070,0x088,0x000,0x020,0x070,0x020},
        // SETTINGS (crisp geometric gear)
        {0x020,0x272,0x1FC,0x0D8,0x78F,0x78F,0x0D8,0x1FC,0x272,0x020,0x000},
        // POWER (IEC power symbol)
        {0x020,0x124,0x222,0x421,0x421,0x401,0x401,0x202,0x1FC,0x000,0x000},
    };
    if ((int)icon < 0 || (int)icon >= 12) return;
    bool ink = !inv;
    for (int r = 0; r < 11; r++) {
        uint16_t bits = BM[icon][r];
        for (int c = 0; c < 11; c++) {
            if ((bits >> (10 - c)) & 1) {
                byok_gfx_pixel(x + c, y + r, ink);
            }
        }
    }
}

// Sharp 0px-radius Windows Phone Live Tile!
// Selected = SOLID filled flat Metro accent tile; Unselected = crisp 1px sharp outline tile
static inline void metro_draw_live_tile(int x, int y, int w, int h,
                                        metro_icon_t icon,
                                        const char *label_lower,
                                        const char *live_sub,
                                        bool selected) {
    if (selected) {
        byok_gfx_fill_rect(x, y, w, h, true);
    } else {
        byok_gfx_fill_rect(x, y, w, h, false);
        byok_gfx_rect(x, y, w, h, true);
    }

    if (w >= 46) {
        // Wide Live Tile: icon on top-left + bold counter/live text on right + lowercase label at bottom-left
        metro_draw_icon11(x + 4, y + 3, icon, selected);
        if (live_sub && live_sub[0]) {
            int sw = byok_gfx_ui_width(live_sub);
            byok_gfx_str_ui_max(x + w - sw - 4, y + 5, live_sub, x + w - 2, selected);
        }
        if (label_lower) {
            byok_gfx_str_ui_max(x + 4, y + h - 8, label_lower, x + w - 3, selected);
        }
    } else {
        // Square Live Tile: centered icon + tiny lowercase label at bottom-left
        metro_draw_icon11(x + (w - 11) / 2, y + 3, icon, selected);
        if (label_lower) {
            byok_gfx_str4x6_n(x + 3, y + h - 7, label_lower, (w - 4) / 4, selected);
        }
    }
}

// ---------- Authentic WP7 Top-Drop Flat Toast Banner ----------

static inline void metro_toast(const char *cat_caps, const char *line1, const char *line2) {
    // Classic WP7 sharp 0px-radius full-width inverted banner sliding down from y=0
    static const int heights[3] = {10, 20, 29};
    for (int s = 0; s < 3; s++) {
        int h = heights[s];
        byok_gfx_fill_rect(0, 0, BYOK_LCD_W, h, true);
        byok_gfx_hline(0, h, BYOK_LCD_W, false); // crisp 1px separator line
        if (s == 2) {
            if (cat_caps) byok_gfx_str4x6(6, 3, cat_caps, true);
            if (line1) byok_gfx_str_ui_max(6, 11, line1, BYOK_LCD_W - 6, true);
            if (line2 && line2[0]) byok_gfx_str4x6_n(6, 20, line2, 56, true);
        }
        byok_lcd_flush();
        if (s < 2) vTaskDelay(pdMS_TO_TICKS(14));
    }
}
