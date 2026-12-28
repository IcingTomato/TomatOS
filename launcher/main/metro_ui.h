#pragma once

// Windows Phone 7 / Zune Metro UI Engine for TomatOS Paper Edition (480x800 220-PPI E-Ink)
// - Crisp 1-bit Helvetica Neue Light (36px Pivot), Regular (26px Item), Sub (17px Meta)
// - Paper-clean zero-animation E-Ink design: high-contrast typography, generous touch targets,
//   50% dithered peeking Pivot tabs, 6px left Metro accent bar, crisp 2x status bar & touch dock.

#include "byok_bsp.h"
#include "metro_fonts.h"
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

static inline int metro_sub_width(const char *s) {
    if (!s) return 0;
    int w = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        if (c < 32 || c > 126) c = '?';
        w += METRO_SUB_FONT[c - 32].adv;
    }
    return w;
}

static inline void metro_pivot_str_clip(int x, int y, const char *s,
                                        int cx0, int cy0, int cx1, int cy1,
                                        bool dimmed) {
    if (!s) return;
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > sw) cx1 = sw;
    if (cy1 > sh) cy1 = sh;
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
                uint32_t bits = g->rows[r];
                if (!bits) continue;
                for (int c = 0; c < g->w; c++) {
                    if ((bits >> (31 - c)) & 1u) {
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
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > sw) cx1 = sw;
    if (cy1 > sh) cy1 = sh;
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
                uint32_t bits = g->rows[r];
                if (!bits) continue;
                for (int c = 0; c < g->w; c++) {
                    if ((bits >> (31 - c)) & 1u) {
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

static inline int metro_sub_str_clip(int x, int y, const char *s,
                                     int cx0, int cy0, int cx1, int cy1,
                                     bool invert) {
    if (!s) return x;
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    if (cx0 < 0) cx0 = 0;
    if (cy0 < 0) cy0 = 0;
    if (cx1 > sw) cx1 = sw;
    if (cy1 > sh) cy1 = sh;
    int cx = x;
    while (*s) {
        unsigned char uc = (unsigned char)*s++;
        if (uc < 32 || uc > 126) uc = '?';
        const metro_sub_glyph_t *g = &METRO_SUB_FONT[uc - 32];
        if (cx >= cx1) break;
        if (cx + g->w > cx0) {
            for (int r = 0; r < METRO_SUB_H; r++) {
                int py = y + r;
                if (py < cy0 || py >= cy1) continue;
                uint16_t bits = g->rows[r];
                if (!bits) continue;
                for (int c = 0; c < g->w; c++) {
                    if ((bits >> (15 - c)) & 1u) {
                        int px = cx + c;
                        if (px >= cx0 && px < cx1) byok_gfx_pixel(px, py, !invert);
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

// Top status bar (y = 0..38) with right-aligned 2x crisp status icons
static inline void metro_draw_status_bar(const char *eyebrow,
                                         bool wifi, bool bt, int batt_pct, bool charging) {
    int sw = BYOK_LCD_W;
    byok_gfx_fill_rect(0, 0, sw, 38, false);
    if (eyebrow && eyebrow[0]) {
        byok_gfx_str_ui_s_max(20, 14, eyebrow, sw - 180, 2, false);
    }
    byok_gfx_draw_status_icons_2x(sw - 16, 12, wifi, bt, batt_pct, charging);
}

// WP7 Panorama / Pivot Header (y = 42..92) — tappable tabs across full 480px width!
// Fills out_tab_x0[i] / out_tab_x1[i] if provided so tapping any tab switches directly.
static inline void metro_draw_pivot_header(const char *const *tabs, int tab_count,
                                           int active_idx,
                                           int *out_tab_x0, int *out_tab_x1,
                                           bool wifi, bool bt, int batt_pct, bool charging) {
    metro_draw_status_bar("TOMATOS PAPER", wifi, bt, batt_pct, charging);
    int sw = BYOK_LCD_W;
    const int gap = 30;
    int x = 20;
    for (int i = 0; i < tab_count; i++) {
        int tw = metro_pivot_width(tabs[i]);
        if (out_tab_x0) out_tab_x0[i] = x - 8;
        if (out_tab_x1) out_tab_x1[i] = x + tw + 8;
        bool dimmed = (i != active_idx);
        metro_pivot_str_clip(x, 44, tabs[i], 0, 40, sw - 12, 92, dimmed);
        if (!dimmed) {
            // Crisp 3px underline under active pivot tab
            byok_gfx_fill_rect(x, 88, tw, 3, true);
        }
        x += tw + gap;
    }
    byok_gfx_hline(20, 94, sw - 40, true);
}

// Clean Metro subpage header (y = 0..94) with tappable "<-" back arrow on left
static inline void metro_draw_sub_header(const char *title_lower, const char *peek_lower,
                                         bool wifi, bool bt, int batt_pct, bool charging) {
    metro_draw_status_bar("TOMATOS PAPER", wifi, bt, batt_pct, charging);
    int sw = BYOK_LCD_W;

    // Back button "<" box (tappable: x=0..64, y=38..96)
    byok_gfx_line(34, 54, 22, 66, true);
    byok_gfx_line(35, 54, 23, 66, true);
    byok_gfx_line(22, 66, 34, 78, true);
    byok_gfx_line(23, 66, 35, 78, true);
    byok_gfx_fill_rect(24, 65, 22, 3, true);

    int x = 62;
    metro_pivot_str_clip(x, 44, title_lower, 58, 40, sw - 16, 92, false);
    if (peek_lower && peek_lower[0]) {
        x += metro_pivot_width(title_lower) + 22;
        metro_pivot_str_clip(x, 44, peek_lower, 58, 40, sw - 16, 92, true);
    }
    byok_gfx_hline(20, 94, sw - 40, true);
}

// Flat 4px Metro scrollbar
static inline void metro_scrollbar(int x, int y, int h, int total, int visible, int scroll) {
    if (total <= visible || visible <= 0 || h < 20) return;
    int th = (h * visible) / total;
    if (th < 28) th = 28;
    if (th > h) th = h;
    int max_s = total - visible;
    if (scroll < 0) scroll = 0;
    if (scroll > max_s) scroll = max_s;
    int ty = y + ((h - th) * scroll) / max_s;
    byok_gfx_fill_rect(x, ty, 4, th, true);
}

// Touch-friendly 64px single/two-line Metro list row (with optional badge + subtle divider)
static inline void metro_draw_row(int y, int row_h,
                                  const char *title, const char *subtext,
                                  const char *right_badge,
                                  bool selected) {
    int sw = BYOK_LCD_W;
    if (selected) {
        // Signature WP7 6px solid left accent bar
        byok_gfx_fill_rect(12, y + 6, 6, row_h - 14, true);
    }

    int tx = selected ? 28 : 22;
    int max_x = sw - 26;

    if (right_badge && right_badge[0]) {
        int bw = byok_gfx_ui_width_s(right_badge, 2);
        int bx = sw - 26 - bw;
        if (selected) {
            byok_gfx_fill_rect(bx - 10, y + 10, bw + 20, 26, true);
            byok_gfx_str_ui_s(bx, y + 17, right_badge, 2, true);
        } else {
            byok_gfx_rect(bx - 10, y + 10, bw + 20, 26, true);
            byok_gfx_str_ui_s(bx, y + 17, right_badge, 2, false);
        }
        max_x = bx - 18;
    }

    int title_y = (subtext && subtext[0]) ? (y + 8) : (y + (row_h - METRO_ITEM_H) / 2);
    metro_item_str_clip(tx, title_y, title, tx, y, max_x, y + row_h, selected, false);
    if (subtext && subtext[0]) {
        metro_sub_str_clip(tx, y + 40, subtext, tx, y, sw - 24, y + row_h, false);
    }

    // Light dotted horizontal hairline separator
    for (int px = 22; px < sw - 22; px += 4) {
        byok_gfx_pixel(px, y + row_h - 1, true);
    }
}

// Bottom Touch Action Bar (y = sh-58 .. sh, up to 4 tappable soft buttons)
static inline void metro_draw_bottom_bar(const char *b0, const char *b1,
                                         const char *b2, const char *b3) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int y0 = sh - 58;
    byok_gfx_fill_rect(0, y0, sw, 58, false);
    byok_gfx_fill_rect(0, y0, sw, 2, true);

    const char *labels[4] = {b0, b1, b2, b3};
    int n = 0;
    for (int i = 0; i < 4; i++) if (labels[i] && labels[i][0]) n++;
    if (n == 0) return;

    int seg_w = sw / n;
    int idx = 0;
    for (int i = 0; i < 4; i++) {
        if (!labels[i] || !labels[i][0]) continue;
        int x0 = idx * seg_w;
        if (idx > 0) byok_gfx_vline(x0, y0 + 12, 34, true);
        int tw = byok_gfx_ui_width_s(labels[i], 2);
        int tx = x0 + (seg_w - tw) / 2;
        if (tx < x0 + 4) tx = x0 + 4;
        byok_gfx_str_ui_s_max(tx, y0 + 23, labels[i], x0 + seg_w - 4, 2, false);
        idx++;
    }
}

static inline void metro_toast(const char *cat_caps, const char *line1, const char *line2) {
    byok_gfx_toast(cat_caps, line1, line2);
}
