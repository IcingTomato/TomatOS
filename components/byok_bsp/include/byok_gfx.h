#pragma once

#include <stdbool.h>
#include <stdint.h>

// Low-level framebuffer primitives (1 = black ink, 0 = white background)
void byok_gfx_clear(bool white);
void byok_gfx_pixel(int x, int y, bool ink);
void byok_gfx_hline(int x, int y, int w, bool ink);
void byok_gfx_vline(int x, int y, int h, bool ink);
void byok_gfx_rect(int x, int y, int w, int h, bool ink);
void byok_gfx_fill_rect(int x, int y, int w, int h, bool ink);
void byok_gfx_invert_rect(int x, int y, int w, int h);
void byok_gfx_round_rect(int x, int y, int w, int h, int r, bool ink);
void byok_gfx_fill_round_rect(int x, int y, int w, int h, int r, bool ink);
void byok_gfx_invert_round_rect_clip(int x, int y, int w, int h, int r,
                                     int cx0, int cy0, int cx1, int cy1);
void byok_gfx_invert_round_rect(int x, int y, int w, int h, int r);

// Crisp 4x6 compact font (60 cols x 13 rows on 240x80!)
void byok_gfx_char4x6(int x, int y, char c, bool invert);
void byok_gfx_str4x6(int x, int y, const char *s, bool invert);
void byok_gfx_str4x6_n(int x, int y, const char *s, int max_chars, bool invert);

// Crisp 5x7 monospace shell font (48 cols x 11 rows on 240x80!)
void byok_gfx_char5x7(int x, int y, char c, bool invert);
void byok_gfx_str5x7(int x, int y, const char *s, bool invert);

// Crisp 6x8 readable font (40 cols x 10 rows on 240x80!)
void byok_gfx_char6x8(int x, int y, char c, bool invert);
void byok_gfx_str6x8(int x, int y, const char *s, bool invert);
void byok_gfx_str6x8_n(int x, int y, const char *s, int max_chars, bool invert);

// Bold 7x12 crisp bitmap font (X11 7x13B, 2px stems -> 34 cols x 6 rows on 240x80!)
void byok_gfx_char7x12(int x, int y, char c, bool invert);
void byok_gfx_str7x12(int x, int y, const char *s, bool invert);
void byok_gfx_str7x12_n(int x, int y, const char *s, int max_chars, bool invert);

// Sleek compact proportional 5px-cap (6px tall) UI font for TomatOS
int  byok_gfx_ui_width(const char *s);
int  byok_gfx_str_ui(int x, int y, const char *s, bool invert);
int  byok_gfx_str_ui_max(int x, int y, const char *s, int max_x, bool invert);
int  byok_gfx_str_ui_clip(int x, int y, const char *s,
                          int cx0, int cy0, int cx1, int cy1, bool invert);

// Pixel-art status icons (7px tall, aligned with 6x8 glcdfont)
void byok_gfx_icon_wifi(int x, int y, bool connected);
void byok_gfx_icon_bt(int x, int y, bool connected);
void byok_gfx_icon_battery(int x, int y, int pct, bool charging);
void byok_gfx_draw_status_icons(int right_x, int y, bool wifi, bool bt, int batt_pct, bool charging);

// High-level UI widgets
void byok_gfx_statusbar(const char *left, const char *right);
void byok_gfx_statusbar_icons(const char *left, bool wifi, bool bt, int batt_pct, bool charging);
void byok_gfx_progress(int x, int y, int w, int h, int pct);
void byok_gfx_scrollbar(int x, int y, int h, int total, int visible, int scroll);
void byok_gfx_scrollbar_f(int x, int y, int h, float total, float visible, float scroll_pos);
void byok_gfx_toast(const char *title, const char *line1, const char *line2);
