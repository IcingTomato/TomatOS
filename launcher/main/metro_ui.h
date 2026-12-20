#pragma once

// Windows Phone 7 / Zune Metro UI Engine for TomatOS (240x80 STN LCD)
// - 1-bit pixel-hinted crisp Pivot (16px) & Item (12px) fonts for maximum STN legibility
// - Clean Pivot panorama header (active tab solid, peeking tabs 50% checkerboard gray)
// - Zero top-left clutter: right-aligned home status icons only
// - Razor-sharp 3px left Metro accent bar + flat 2px scrollbar + top-drop Metro toast

#include "byok_bsp.h"
#include "metro_fonts.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <ctype.h>
#include <string.h>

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
        if (cx + g->w > cx0) {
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

// Compute left edge of right-aligned status icons so Pivot tabs clip cleanly before them
static inline int metro_draw_status_corner(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_draw_status_icons(BYOK_LCD_W - 4, 2, wifi, bt, batt_pct, charging);
    // Reserve ~68px (or ~76px when charging bolt + 100%) on top-right
    return charging ? 160 : 168;
}

// Clean WP7 Pivot Header (y = 2..18, zero eyebrow clutter above!)
static inline void metro_draw_pivot_header(const char *const *tabs, int tab_count,
                                           int active_idx, int slide_px,
                                           bool wifi, bool bt, int batt_pct, bool charging) {
    int clip_rx = metro_draw_status_corner(wifi, bt, batt_pct, charging);
    const int gap = 14;
    int x = 6 + slide_px;

    if (slide_px > 2 && tab_count > 1) {
        int prev_idx = (active_idx + tab_count - 1) % tab_count;
        int pw = metro_pivot_width(tabs[prev_idx]);
        metro_pivot_str_clip(x - gap - pw, 2, tabs[prev_idx], 0, 0, clip_rx, 20, true);
    }

    for (int k = 0; k < tab_count; k++) {
        int idx = (active_idx + k) % tab_count;
        bool dimmed = (k > 0);
        metro_pivot_str_clip(x, 2, tabs[idx], 0, 0, clip_rx, 20, dimmed);
        x += metro_pivot_width(tabs[idx]) + gap;
        if (x >= clip_rx) break;
    }
}

// Clean Metro subpage header (e.g. "wi-fi", "bluetooth", "contrast", "about")
static inline void metro_draw_sub_header(const char *title_lower, const char *peek_lower,
                                         int slide_px,
                                         bool wifi, bool bt, int batt_pct, bool charging) {
    int clip_rx = metro_draw_status_corner(wifi, bt, batt_pct, charging);
    int x = 6 + slide_px;
    metro_pivot_str_clip(x, 2, title_lower, 0, 0, clip_rx, 20, false);
    if (peek_lower && peek_lower[0]) {
        x += metro_pivot_width(title_lower) + 14;
        metro_pivot_str_clip(x, 2, peek_lower, 0, 0, clip_rx, 20, true);
    }
}

// Razor-sharp 2px flat Metro scrollbar (0px radius)
static inline void metro_scrollbar(int x, int y, int h, float total, float visible, float scroll_pos) {
    if (total <= visible || visible <= 0.0f || h < 8) return;
    int th = (int)((h * visible) / total + 0.5f);
    if (th < 6) th = 6;
    if (th > h) th = h;
    float max_s = total - visible;
    if (scroll_pos < 0.0f) scroll_pos = 0.0f;
    if (scroll_pos > max_s) scroll_pos = max_s;
    int ty = y + (int)(((float)(h - th) * scroll_pos) / max_s + 0.5f);
    byok_gfx_fill_rect(x, ty, 2, th, true);
}

// Clean single-line Metro list item (16px stride -> 3.5 crisp items visible!)
static inline void metro_draw_single_item(int y, int sx,
                                          const char *title_lower,
                                          const char *right_badge,
                                          bool selected, int clip_y0, int clip_y1) {
    if (y + 14 < clip_y0 || y > clip_y1) return;
    int tx = (selected ? 10 : 7) + sx;
    int max_x = 232;
    if (right_badge && right_badge[0]) {
        int bw = byok_gfx_ui_width(right_badge);
        int bx = 232 - bw;
        if (selected) {
            int ry0 = y + 1;
            if (ry0 >= clip_y0 && ry0 + 9 <= clip_y1) {
                byok_gfx_fill_rect(bx - 3 + sx, ry0, bw + 5, 9, true);
                byok_gfx_str_ui_clip(bx + sx, ry0 + 2, right_badge, bx - 3 + sx, clip_y0, 236, clip_y1, true);
            }
        } else {
            byok_gfx_str_ui_clip(bx + sx, y + 3, right_badge, bx - 2, clip_y0, 236, clip_y1, false);
        }
        max_x = bx - 8;
    }
    metro_item_str_clip(tx, y, title_lower, 6, clip_y0, max_x, clip_y1, false, false);
}

// Clean two-line Metro list item (for Settings: title + concise value underneath)
static inline void metro_draw_two_line_item(int y, int sx,
                                            const char *title_lower, const char *subtext,
                                            const char *right_badge,
                                            bool selected, int clip_y0, int clip_y1) {
    if (y + 20 < clip_y0 || y > clip_y1) return;
    int tx = (selected ? 10 : 7) + sx;
    int max_x = 232;
    if (right_badge && right_badge[0]) {
        int bw = byok_gfx_ui_width(right_badge);
        int bx = 232 - bw;
        if (selected) {
            int ry0 = y + 1;
            if (ry0 >= clip_y0 && ry0 + 9 <= clip_y1) {
                byok_gfx_fill_rect(bx - 3 + sx, ry0, bw + 5, 9, true);
                byok_gfx_str_ui_clip(bx + sx, ry0 + 2, right_badge, bx - 3 + sx, clip_y0, 236, clip_y1, true);
            }
        } else {
            byok_gfx_str_ui_clip(bx + sx, y + 3, right_badge, bx - 2, clip_y0, 236, clip_y1, false);
        }
        max_x = bx - 8;
    }

    metro_item_str_clip(tx, y, title_lower, 6, clip_y0, max_x, clip_y1, false, false);
    if (subtext && subtext[0]) {
        byok_gfx_str_ui_clip(tx, y + 12, subtext, 6, clip_y0, 232, clip_y1, false);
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

// Authentic WP7 top-drop sharp flat toast banner
static inline void metro_toast(const char *cat_caps, const char *line1, const char *line2) {
    static const int heights[3] = {10, 20, 29};
    for (int s = 0; s < 3; s++) {
        int h = heights[s];
        byok_gfx_fill_rect(0, 0, BYOK_LCD_W, h, true);
        byok_gfx_hline(0, h, BYOK_LCD_W, false);
        if (s == 2) {
            if (cat_caps) byok_gfx_str4x6(6, 3, cat_caps, true);
            if (line1) byok_gfx_str_ui_max(6, 11, line1, BYOK_LCD_W - 6, true);
            if (line2 && line2[0]) byok_gfx_str4x6_n(6, 20, line2, 56, true);
        }
        byok_lcd_flush();
        if (s < 2) vTaskDelay(pdMS_TO_TICKS(14));
    }
}
