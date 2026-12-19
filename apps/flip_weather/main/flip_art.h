#pragma once

// Mechanical Flip-Clock Digit Renderer & 24x24 Pixel-Art Weather Icons for TomatOS (240x80)

#include "byok_bsp.h"
#include <stdint.h>
#include <stdbool.h>

// ============================================================================
// Crisp Swiss Mechanical Flip-Clock Digits (22x42 logical grid -> rendered on 34x58 black card)
// Uses thick 5px rounded-corner geometric strokes so digits remain razor-sharp even
// while vertically foreshortened during 3D mechanical flip animation!
// ============================================================================

// 22x42 glyph bitmap rendered procedurally onto a tiny 42x22 lookup (stored in static RAM once)
#define FLIP_GW 22
#define FLIP_GH 42

static uint32_t s_flip_glyphs[10][FLIP_GH];
static bool     s_flip_glyphs_ready = false;

static void fg_fill(int d, int x0, int y0, int w, int h) {
    for (int y = y0; y < y0 + h; y++) {
        if (y < 0 || y >= FLIP_GH) continue;
        for (int x = x0; x < x0 + w; x++) {
            if (x < 0 || x >= FLIP_GW) continue;
            s_flip_glyphs[d][y] |= (1u << (FLIP_GW - 1 - x));
        }
    }
}

static void fg_clear_px(int d, int x, int y) {
    if (x < 0 || x >= FLIP_GW || y < 0 || y >= FLIP_GH) return;
    s_flip_glyphs[d][y] &= ~(1u << (FLIP_GW - 1 - x));
}

static void fg_round_outer(int d, int x0, int y0, int w, int h, bool tl, bool tr, bool bl, bool br) {
    if (tl) { fg_clear_px(d, x0, y0); fg_clear_px(d, x0 + 1, y0); fg_clear_px(d, x0, y0 + 1); }
    if (tr) { fg_clear_px(d, x0 + w - 1, y0); fg_clear_px(d, x0 + w - 2, y0); fg_clear_px(d, x0 + w - 1, y0 + 1); }
    if (bl) { fg_clear_px(d, x0, y0 + h - 1); fg_clear_px(d, x0 + 1, y0 + h - 1); fg_clear_px(d, x0, y0 + h - 2); }
    if (br) { fg_clear_px(d, x0 + w - 1, y0 + h - 1); fg_clear_px(d, x0 + w - 2, y0 + h - 1); fg_clear_px(d, x0 + w - 1, y0 + h - 2); }
}

static void flip_art_init(void) {
    if (s_flip_glyphs_ready) return;
    for (int d = 0; d < 10; d++) {
        for (int y = 0; y < FLIP_GH; y++) s_flip_glyphs[d][y] = 0;
    }

    // Stroke thickness T = 5px, mid bar at y = 18..22 (5px), height 42 (0..41), width 22 (0..21)
    const int W = FLIP_GW, H = FLIP_GH, T = 5, MY = 18;

    // 0: bold stadium ring
    fg_fill(0, 0, 0, W, T);
    fg_fill(0, 0, H - T, W, T);
    fg_fill(0, 0, 0, T, H);
    fg_fill(0, W - T, 0, T, H);
    fg_round_outer(0, 0, 0, W, H, true, true, true, true);
    // slight inner corner softening
    fg_fill(0, T, T, 1, 1); fg_fill(0, W - T - 1, T, 1, 1);
    fg_fill(0, T, H - T - 1, 1, 1); fg_fill(0, W - T - 1, H - T - 1, 1, 1);

    // 1: clean Braun-style upright pillar with subtle top serif & base
    fg_fill(1, 9, 0, 6, H);
    fg_fill(1, 4, 3, 6, 4);
    fg_fill(1, 6, 1, 4, 3);
    fg_fill(1, 3, H - T, 16, T);
    fg_round_outer(1, 3, H - T, 16, T, true, true, false, false);

    // 2: clean rounded S-curve top + diagonal/stepped lower + crisp base
    fg_fill(2, 0, 0, W, T);
    fg_fill(2, W - T, 0, T, MY + T);
    fg_fill(2, 0, MY, W, T);
    fg_fill(2, 0, MY, T, H - MY);
    fg_fill(2, 0, H - T, W, T);
    fg_round_outer(2, 0, 0, W, H, true, true, false, false);
    fg_round_outer(2, 0, MY, W, T, true, false, false, false);
    fg_clear_px(2, W - 1, MY + T - 1); fg_clear_px(2, W - 2, MY + T - 1); fg_clear_px(2, W - 1, MY + T - 2);

    // 3: bold rounded 3
    fg_fill(3, 0, 0, W, T);
    fg_fill(3, 4, MY, W - 4, T);
    fg_fill(3, 0, H - T, W, T);
    fg_fill(3, W - T, 0, T, H);
    fg_round_outer(3, 0, 0, W, H, true, true, true, true);
    fg_clear_px(3, W - 1, MY); fg_clear_px(3, W - 1, MY + T - 1);

    // 4: open bold 4
    fg_fill(4, 0, 0, T, MY + T);
    fg_fill(4, 0, MY + 2, W, T);
    fg_fill(4, W - T - 2, 0, T, H);

    // 5: bold rounded 5
    fg_fill(5, 0, 0, W, T);
    fg_fill(5, 0, 0, T, MY + T);
    fg_fill(5, 0, MY, W, T);
    fg_fill(5, W - T, MY, T, H - MY);
    fg_fill(5, 0, H - T, W, T);
    fg_round_outer(5, 0, MY, W, H - MY, false, true, true, true);

    // 6: bold rounded 6
    fg_fill(6, 0, 0, W, T);
    fg_fill(6, 0, 0, T, H);
    fg_fill(6, 0, MY, W, T);
    fg_fill(6, W - T, MY, T, H - MY);
    fg_fill(6, 0, H - T, W, T);
    fg_round_outer(6, 0, 0, W, H, true, true, true, true);
    fg_round_outer(6, 0, MY, W, H - MY, false, true, true, true);

    // 7: crisp bold 7 with subtle angled stem
    fg_fill(7, 0, 0, W, T);
    for (int y = T; y < H; y++) {
        int sx = (W - T) - ((y - T) * 7) / (H - T);
        fg_fill(7, sx, y, T, 1);
    }

    // 8: double stadium ring
    fg_fill(8, 0, 0, W, T);
    fg_fill(8, 0, MY, W, T);
    fg_fill(8, 0, H - T, W, T);
    fg_fill(8, 0, 0, T, H);
    fg_fill(8, W - T, 0, T, H);
    fg_round_outer(8, 0, 0, W, H, true, true, true, true);
    fg_clear_px(8, 0, MY + 2); fg_clear_px(8, W - 1, MY + 2);

    // 9: bold rounded 9
    fg_fill(9, 0, 0, W, T);
    fg_fill(9, 0, 0, T, MY + T);
    fg_fill(9, 0, MY, W, T);
    fg_fill(9, W - T, 0, T, H);
    fg_fill(9, 0, H - T, W, T);
    fg_round_outer(9, 0, 0, W, H, true, true, true, true);
    fg_round_outer(9, 0, 0, W, MY + T, true, true, true, false);

    s_flip_glyphs_ready = true;
}

// Draw vertical slice of glyph `d` scaled onto card region [y_start .. y_end) inside card [cx..cx+cw)
static void draw_glyph_half_scaled(int cx, int cw, int card_y, int card_h,
                                   int digit, bool top_half, float scale) {
    if (digit < 0 || digit > 9) return;
    if (scale <= 0.02f) return;
    int gx0 = cx + (cw - FLIP_GW) / 2;
    int gy_top = card_y + (card_h - FLIP_GH) / 2;
    int y_mid = card_y + card_h / 2;
    int half_card = card_h / 2;

    if (top_half) {
        int flap_h = (int)((float)half_card * scale + 0.5f);
        if (flap_h < 1) return;
        int flap_top = y_mid - flap_h;
        // Solid black folding flap background
        int inset_top = (scale > 0.85f) ? 2 : 1;
        byok_gfx_fill_round_rect(cx, flap_top, cw, flap_h, inset_top, true);
        // Subtle 1px white rim along bottom leading edge while mid-flip
        if (scale < 0.96f && flap_h >= 2) {
            byok_gfx_hline(cx + 1, y_mid - 1, cw - 2, false);
        }
        // Map each screen row py in [flap_top .. y_mid-1] back to unscaled top-half coordinate
        for (int py = flap_top; py < y_mid; py++) {
            float rel = (float)(py - flap_top) / (float)flap_h; // 0..1 across top half of card
            int src_card_y = card_y + (int)(rel * (float)half_card);
            int gy = src_card_y - gy_top;
            if (gy < 0 || gy >= FLIP_GH / 2) continue;
            uint32_t row = s_flip_glyphs[digit][gy];
            for (int gx = 0; gx < FLIP_GW; gx++) {
                if ((row >> (FLIP_GW - 1 - gx)) & 1u) {
                    byok_gfx_pixel(gx0 + gx, py, false); // crisp white digit on black card
                }
            }
        }
    } else {
        int flap_h = (int)((float)half_card * scale + 0.5f);
        if (flap_h < 1) return;
        int flap_bot = y_mid + flap_h;
        // Solid black unfolding lower flap background
        int inset_bot = (scale > 0.85f) ? 2 : 1;
        byok_gfx_fill_round_rect(cx, y_mid, cw, flap_h, inset_bot, true);
        // Subtle 1px white rim along swinging bottom edge while mid-flip
        if (scale < 0.96f && flap_h >= 2) {
            byok_gfx_hline(cx + 1, flap_bot - 1, cw - 2, false);
        }
        for (int py = y_mid; py < flap_bot; py++) {
            float rel = (float)(py - y_mid) / (float)flap_h; // 0..1 across bottom half of card
            int src_card_y = y_mid + (int)(rel * (float)half_card);
            int gy = src_card_y - gy_top;
            if (gy < FLIP_GH / 2 || gy >= FLIP_GH) continue;
            uint32_t row = s_flip_glyphs[digit][gy];
            for (int gx = 0; gx < FLIP_GW; gx++) {
                if ((row >> (FLIP_GW - 1 - gx)) & 1u) {
                    byok_gfx_pixel(gx0 + gx, py, false);
                }
            }
        }
    }
}

// Draw a mechanical flip-clock card at (x, y, w, h).
// progress: 0.0 -> 1.0 transitions from old_d to new_d (pass 1.0 when settled!).
static void flip_draw_card(int x, int y, int w, int h, int old_d, int new_d, float progress) {
    flip_art_init();
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;

    int y_mid = y + h / 2;

    // 1. Base static card: top half shows new_d, bottom half shows (progress < 1 ? old_d : new_d)
    byok_gfx_fill_round_rect(x, y, w, h, 2, true);
    int gx0 = x + (w - FLIP_GW) / 2;
    int gy0 = y + (h - FLIP_GH) / 2;
    int top_d = new_d;
    int bot_d = (progress < 1.0f) ? old_d : new_d;

    for (int gy = 0; gy < FLIP_GH; gy++) {
        int py = gy0 + gy;
        int d = (py < y_mid) ? top_d : bot_d;
        if (d < 0 || d > 9) continue;
        uint32_t row = s_flip_glyphs[d][gy];
        for (int gx = 0; gx < FLIP_GW; gx++) {
            if ((row >> (FLIP_GW - 1 - gx)) & 1u) {
                byok_gfx_pixel(gx0 + gx, py, false);
            }
        }
    }

    // 2. Animated mechanical flap (Phase 1: top leaf folds down; Phase 2: bottom leaf unfolds down)
    if (progress < 0.5f) {
        // Ease-in gravity acceleration as top leaf falls forward
        float t = progress * 2.0f;
        float scale = 1.0f - (t * t);
        draw_glyph_half_scaled(x, w, y, h, old_d, true, scale);
    } else if (progress < 1.0f) {
        // Ease-out snap as bottom leaf unfolds into place
        float t = (progress - 0.5f) * 2.0f;
        float inv = 1.0f - t;
        float scale = 1.0f - (inv * inv);
        draw_glyph_half_scaled(x, w, y, h, new_d, false, scale);
    }

    // 3. Authentic mechanical center split hinge line + tiny side notches
    byok_gfx_hline(x, y_mid, w, false);
    byok_gfx_fill_rect(x, y_mid - 2, 2, 5, false);
    byok_gfx_fill_rect(x + w - 2, y_mid - 2, 2, 5, false);
    byok_gfx_vline(x + 1, y_mid - 1, 3, true);
    byok_gfx_vline(x + w - 2, y_mid - 1, 3, true);
}

static void flip_draw_colon(int x, int y_mid, bool on) {
    if (!on) return;
    byok_gfx_fill_round_rect(x, y_mid - 11, 3, 4, 1, true);
    byok_gfx_fill_round_rect(x, y_mid + 7,  3, 4, 1, true);
}

// ============================================================================
// Crisp 24x24 Monochrome Pixel-Art Weather Icons (WMO Weather Code mapped)
// ============================================================================
typedef enum {
    WICON_SUN = 0,
    WICON_MOON,
    WICON_PARTLY,
    WICON_CLOUD,
    WICON_FOG,
    WICON_RAIN,
    WICON_STORM,
    WICON_SNOW,
    WICON_SYNC,
} weather_icon_t;

static weather_icon_t weather_code_to_icon(int wmo, bool is_day) {
    if (wmo < 0) return WICON_SYNC;
    if (wmo == 0) return is_day ? WICON_SUN : WICON_MOON;
    if (wmo == 1 || wmo == 2) return WICON_PARTLY;
    if (wmo == 3) return WICON_CLOUD;
    if (wmo == 45 || wmo == 48) return WICON_FOG;
    if ((wmo >= 51 && wmo <= 67) || (wmo >= 80 && wmo <= 82)) return WICON_RAIN;
    if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) return WICON_SNOW;
    if (wmo >= 95) return WICON_STORM;
    return WICON_CLOUD;
}

static const char *weather_code_label(int wmo, bool is_day) {
    if (wmo < 0) return "Syncing";
    if (wmo == 0) return is_day ? "Clear" : "Clear Night";
    if (wmo == 1) return "Mainly Clr";
    if (wmo == 2) return "Partly Cld";
    if (wmo == 3) return "Overcast";
    if (wmo == 45 || wmo == 48) return "Foggy";
    if (wmo >= 51 && wmo <= 57) return "Drizzle";
    if (wmo >= 61 && wmo <= 65) return "Rain";
    if (wmo == 66 || wmo == 67) return "Frz Rain";
    if (wmo >= 71 && wmo <= 77) return "Snow";
    if (wmo >= 80 && wmo <= 82) return "Showers";
    if (wmo == 85 || wmo == 86) return "Snow Shwr";
    if (wmo >= 95) return "Storm";
    return "Cloudy";
}

// Helper: draw filled circle on framebuffer
static void wx_fill_circle(int cx, int cy, int r, bool ink) {
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2) byok_gfx_pixel(cx + dx, cy + dy, ink);
        }
    }
}

static void wx_draw_cloud(int x, int y, bool filled) {
    // Classic crisp fluffy pixel cloud (~20x11 at x+2..x+21, y..y+10)
    wx_fill_circle(x + 8,  y + 6, 4, true);
    wx_fill_circle(x + 14, y + 5, 5, true);
    wx_fill_circle(x + 18, y + 7, 3, true);
    byok_gfx_fill_rect(x + 7, y + 6, 12, 5, true);
    if (!filled) {
        wx_fill_circle(x + 8,  y + 6, 2, false);
        wx_fill_circle(x + 14, y + 5, 3, false);
        wx_fill_circle(x + 18, y + 7, 1, false);
        byok_gfx_fill_rect(x + 8, y + 7, 10, 2, false);
    }
}

static void weather_draw_icon24(int x, int y, weather_icon_t ic) {
    switch (ic) {
        case WICON_SUN: {
            int cx = x + 12, cy = y + 12;
            wx_fill_circle(cx, cy, 5, true);
            wx_fill_circle(cx, cy, 3, false);
            // 8 crisp sun rays
            byok_gfx_vline(cx, y + 1, 4, true);
            byok_gfx_vline(cx, y + 19, 4, true);
            byok_gfx_hline(x + 1, cy, 4, true);
            byok_gfx_hline(x + 19, cy, 4, true);
            for (int k = 0; k < 3; k++) {
                byok_gfx_pixel(x + 4 + k, y + 4 + k, true);
                byok_gfx_pixel(x + 19 - k, y + 4 + k, true);
                byok_gfx_pixel(x + 4 + k, y + 19 - k, true);
                byok_gfx_pixel(x + 19 - k, y + 19 - k, true);
            }
            break;
        }
        case WICON_MOON: {
            wx_fill_circle(x + 11, y + 12, 7, true);
            wx_fill_circle(x + 15, y + 10, 6, false);
            // Two tiny twinkling stars
            byok_gfx_pixel(x + 19, y + 5, true);
            byok_gfx_pixel(x + 18, y + 6, true); byok_gfx_pixel(x + 19, y + 6, true); byok_gfx_pixel(x + 20, y + 6, true);
            byok_gfx_pixel(x + 19, y + 7, true);
            byok_gfx_pixel(x + 20, y + 14, true);
            break;
        }
        case WICON_PARTLY: {
            // Sun peeking top-left + crisp hollow cloud bottom-right
            wx_fill_circle(x + 8, y + 8, 4, true);
            wx_fill_circle(x + 8, y + 8, 2, false);
            byok_gfx_vline(x + 8, y + 1, 2, true);
            byok_gfx_hline(x + 1, y + 8, 2, true);
            byok_gfx_pixel(x + 3, y + 3, true);
            byok_gfx_pixel(x + 13, y + 3, true);
            // White halo behind cloud
            wx_fill_circle(x + 14, y + 13, 6, false);
            wx_draw_cloud(x + 1, y + 9, false);
            break;
        }
        case WICON_CLOUD: {
            wx_draw_cloud(x + 1, y + 7, false);
            break;
        }
        case WICON_FOG: {
            wx_draw_cloud(x + 1, y + 3, false);
            byok_gfx_hline(x + 3, y + 16, 17, true);
            byok_gfx_hline(x + 5, y + 19, 15, true);
            byok_gfx_hline(x + 3, y + 22, 13, true);
            break;
        }
        case WICON_RAIN: {
            wx_draw_cloud(x + 1, y + 2, false);
            // Angled raindrops
            for (int r = 0; r < 3; r++) {
                int rx = x + 6 + r * 5;
                byok_gfx_pixel(rx + 1, y + 15, true);
                byok_gfx_pixel(rx,     y + 16, true);
                byok_gfx_pixel(rx,     y + 17, true);
                byok_gfx_pixel(rx - 1, y + 19, true);
                byok_gfx_pixel(rx - 1, y + 20, true);
            }
            break;
        }
        case WICON_STORM: {
            wx_draw_cloud(x + 1, y + 2, true);
            // Crisp lightning bolt
            byok_gfx_pixel(x + 13, y + 13, true); byok_gfx_pixel(x + 12, y + 14, true);
            byok_gfx_hline(x + 10, y + 15, 5, true);
            byok_gfx_hline(x + 11, y + 16, 5, true);
            byok_gfx_pixel(x + 13, y + 17, true); byok_gfx_pixel(x + 12, y + 18, true);
            byok_gfx_pixel(x + 11, y + 19, true); byok_gfx_pixel(x + 10, y + 20, true);
            // Side raindrops
            byok_gfx_vline(x + 6, y + 15, 3, true);
            byok_gfx_vline(x + 18, y + 15, 3, true);
            break;
        }
        case WICON_SNOW: {
            wx_draw_cloud(x + 1, y + 2, false);
            // 3 crisp pixel snowflakes
            static const int sx[3] = {6, 12, 18};
            static const int sy[3] = {17, 20, 17};
            for (int k = 0; k < 3; k++) {
                int cx = x + sx[k], cy = y + sy[k];
                byok_gfx_hline(cx - 1, cy, 3, true);
                byok_gfx_vline(cx, cy - 1, 3, true);
            }
            break;
        }
        case WICON_SYNC:
        default: {
            // Crisp clock/globe sync icon
            wx_fill_circle(x + 12, y + 12, 8, true);
            wx_fill_circle(x + 12, y + 12, 6, false);
            byok_gfx_vline(x + 12, y + 7, 6, true);
            byok_gfx_hline(x + 12, y + 12, 4, true);
            break;
        }
    }
}
