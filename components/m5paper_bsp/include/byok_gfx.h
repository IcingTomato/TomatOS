#pragma once

#include <stdbool.h>
#include <stdint.h>

// Low-level framebuffer primitives (1 = black ink, 0 = white paper)
void byok_gfx_clear(bool white);
void byok_gfx_pixel(int x, int y, bool ink);
void byok_gfx_hline(int x, int y, int w, bool ink);
void byok_gfx_vline(int x, int y, int h, bool ink);
void byok_gfx_rect(int x, int y, int w, int h, bool ink);
void byok_gfx_fill_rect(int x, int y, int w, int h, bool ink);
void byok_gfx_fill_gray(int x, int y, int w, int h, int level); // 0=white, 1=light 25%, 2=med 50%, 3=black
void byok_gfx_invert_rect(int x, int y, int w, int h);
void byok_gfx_round_rect(int x, int y, int w, int h, int r, bool ink);
void byok_gfx_fill_round_rect(int x, int y, int w, int h, int r, bool ink);
void byok_gfx_invert_round_rect_clip(int x, int y, int w, int h, int r,
                                     int cx0, int cy0, int cx1, int cy1);
void byok_gfx_invert_round_rect(int x, int y, int w, int h, int r);
void byok_gfx_line(int x0, int y0, int x1, int y1, bool ink);
void byok_gfx_circle(int cx, int cy, int r, bool ink);

// Scaled bitmap text helpers (ideal for 220 PPI 480x800 E-Ink!)
void byok_gfx_char5x7_s(int x, int y, char c, int scale, bool invert);
void byok_gfx_str5x7_s(int x, int y, const char *s, int scale, bool invert);
void byok_gfx_char7x12_s(int x, int y, char c, int scale, bool invert);
void byok_gfx_str7x12_s(int x, int y, const char *s, int scale, bool invert);
void byok_gfx_str7x12_s_max(int x, int y, const char *s, int max_x, int scale, bool invert);
int  byok_gfx_ui_width_s(const char *s, int scale);
int  byok_gfx_str_ui_s(int x, int y, const char *s, int scale, bool invert);
int  byok_gfx_str_ui_s_max(int x, int y, const char *s, int max_x, int scale, bool invert);

// Crisp 4x6, 5x7, 6x8, 7x12 and proportional UI fonts (BYOK API compatible)
void byok_gfx_char4x6(int x, int y, char c, bool invert);
void byok_gfx_str4x6(int x, int y, const char *s, bool invert);
void byok_gfx_str4x6_n(int x, int y, const char *s, int max_chars, bool invert);
void byok_gfx_char5x7(int x, int y, char c, bool invert);
void byok_gfx_str5x7(int x, int y, const char *s, bool invert);
void byok_gfx_char6x8(int x, int y, char c, bool invert);
void byok_gfx_str6x8(int x, int y, const char *s, bool invert);
void byok_gfx_str6x8_n(int x, int y, const char *s, int max_chars, bool invert);
void byok_gfx_char7x12(int x, int y, char c, bool invert);
void byok_gfx_str7x12(int x, int y, const char *s, bool invert);
void byok_gfx_str7x12_n(int x, int y, const char *s, int max_chars, bool invert);

int  byok_gfx_ui_width(const char *s);
int  byok_gfx_str_ui(int x, int y, const char *s, bool invert);
int  byok_gfx_str_ui_max(int x, int y, const char *s, int max_x, bool invert);
int  byok_gfx_str_ui_clip(int x, int y, const char *s,
                          int cx0, int cy0, int cx1, int cy1, bool invert);

// Pixel-art status icons (1x and 2x for 220 PPI E-Ink)
void byok_gfx_icon_wifi(int x, int y, bool connected);
void byok_gfx_icon_bt(int x, int y, bool connected);
void byok_gfx_icon_battery(int x, int y, int pct, bool charging);
void byok_gfx_icon_wifi_2x(int x, int y, bool connected);
void byok_gfx_icon_bt_2x(int x, int y, bool connected);
void byok_gfx_icon_battery_2x(int x, int y, int pct, bool charging);
void byok_gfx_draw_status_icons(int right_x, int y, bool wifi, bool bt, int batt_pct, bool charging);
void byok_gfx_draw_status_icons_2x(int right_x, int y, bool wifi, bool bt, int batt_pct, bool charging);

// High-level UI widgets
void byok_gfx_statusbar(const char *left, const char *right);
void byok_gfx_statusbar_icons(const char *left, bool wifi, bool bt, int batt_pct, bool charging);
void byok_gfx_progress(int x, int y, int w, int h, int pct);
void byok_gfx_scrollbar(int x, int y, int h, int total, int visible, int scroll);
void byok_gfx_scrollbar_f(int x, int y, int h, float total, float visible, float scroll_pos);
void byok_gfx_toast(const char *title, const char *line1, const char *line2);
