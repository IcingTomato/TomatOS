// TomatOS Paper Flip Clock & Weather Station (02_Flip_Weather.bin)
// Built for PaperMono-Lite 480x800 (Portrait) & 800x480 (Landscape) E-Ink Desk Display!
// - Refreshes cleanly ONCE PER MINUTE (zero wasteful E-Ink wear!)
// - Onboard RX8130CE Hardware RTC keeps instant offline time + periodic Wi-Fi NTP & Open-Meteo weather
// - 3 views (tap screen or swipe L/R):
//     0: Desk Station (Giant Swiss Flip Clock HH:MM + Live Weather + 3-Day Forecast — all on one paper sheet!)
//     1: Giant Poster Flip Clock (Full-screen HH:MM mechanical flip cards — awesome in Landscape 800x480!)
//     2: Detailed Weather Dashboard (Large icon, current conditions, feels-like, humidity, wind, 3-day outlook)
// - Touch bottom dock: VIEW | SYNC | ROTATE | TOMATOS

#include "byok_bsp.h"
#include "flip_art.h"
#include "rtc_pcf8563.h"
#include "weather_net.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "flip_weather";
#define VIEW_NVS_NS "m5p_wx"

typedef enum {
    VIEW_DESK = 0,
    VIEW_POSTER,
    VIEW_FORECAST,
    VIEW_COUNT,
} wx_view_t;

static wx_view_t           s_view = VIEW_DESK;
static bool                s_landscape = false;
static int                 s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

static void prefs_load(void) {
    nvs_handle_t h;
    if (nvs_open(VIEW_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0, ls = 0;
    if (nvs_get_u8(h, "view", &v) == ESP_OK && v < VIEW_COUNT) s_view = (wx_view_t)v;
    if (nvs_get_u8(h, "land", &ls) == ESP_OK) s_landscape = (ls != 0);
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(VIEW_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "view", (uint8_t)s_view);
    nvs_set_u8(h, "land", s_landscape ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static int conv_temp(float c, bool fahr) {
    return (int)lroundf(fahr ? (c * 9.0f / 5.0f + 32.0f) : c);
}

static const char *wday_str(int wday) {
    static const char *W[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    return (wday >= 0 && wday < 7) ? W[wday] : "---";
}

static const char *date_to_wday_label(const char *iso, int idx) {
    if (idx == 0) return "TODAY";
    int y = 0, m = 0, d = 0;
    if (sscanf(iso, "%d-%d-%d", &y, &m, &d) != 3) return (idx == 1) ? "TMRW" : "DAY+2";
    static const int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    return wday_str((y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7);
}

// High-resolution scaled Swiss flip card for 220-PPI E-Ink!
static void draw_big_flip_card(int x, int y, int w, int h, int digit, int scale) {
    flip_art_init();
    byok_gfx_fill_round_rect(x, y, w, h, 10, true);
    int gw = FLIP_GW * scale;
    int gh = FLIP_GH * scale;
    int gx0 = x + (w - gw) / 2;
    int gy0 = y + (h - gh) / 2;
    if (digit >= 0 && digit <= 9) {
        for (int gy = 0; gy < FLIP_GH; gy++) {
            uint32_t row = s_flip_glyphs[digit][gy];
            for (int gx = 0; gx < FLIP_GW; gx++) {
                if ((row >> (FLIP_GW - 1 - gx)) & 1u) {
                    byok_gfx_fill_rect(gx0 + gx * scale, gy0 + gy * scale, scale, scale, false);
                }
            }
        }
    }
    int y_mid = y + h / 2;
    byok_gfx_fill_rect(x, y_mid - 2, w, 4, false);
    byok_gfx_fill_rect(x, y_mid - 6, 6, 12, false);
    byok_gfx_fill_rect(x + w - 6, y_mid - 6, 6, 12, false);
}

// 2x scaled crisp weather icon (48x48) from 24x24 pixel art using framebuffer blit
static void draw_weather_icon_scaled(int x, int y, weather_icon_t ic, int scale) {
    // Render into small temporary 24x24 bitmap by borrowing top-left? No — draw directly at scale!
    // Simple clean scaled primitives for all weather states:
    int s = scale;
    int cx = x + 12 * s, cy = y + 12 * s;
    switch (ic) {
        case WICON_SUN:
            byok_gfx_circle(cx, cy, 5 * s, true);
            byok_gfx_circle(cx, cy, 5 * s - 1, true);
            byok_gfx_fill_rect(cx - s / 2, y + 1 * s, s, 4 * s, true);
            byok_gfx_fill_rect(cx - s / 2, y + 19 * s, s, 4 * s, true);
            byok_gfx_fill_rect(x + 1 * s, cy - s / 2, 4 * s, s, true);
            byok_gfx_fill_rect(x + 19 * s, cy - s / 2, 4 * s, s, true);
            byok_gfx_line(x + 4 * s, y + 4 * s, x + 7 * s, y + 7 * s, true);
            byok_gfx_line(x + 20 * s, y + 4 * s, x + 17 * s, y + 7 * s, true);
            byok_gfx_line(x + 4 * s, y + 20 * s, x + 7 * s, y + 17 * s, true);
            byok_gfx_line(x + 20 * s, y + 20 * s, x + 17 * s, y + 17 * s, true);
            break;
        case WICON_MOON:
            wx_fill_circle(cx - s, cy, 7 * s, true);
            wx_fill_circle(cx + 3 * s, cy - 2 * s, 6 * s, false);
            byok_gfx_fill_rect(x + 18 * s, y + 5 * s, 2 * s, 2 * s, true);
            break;
        case WICON_PARTLY:
            byok_gfx_circle(x + 8 * s, y + 8 * s, 4 * s, true);
            wx_fill_circle(x + 13 * s, y + 14 * s, 5 * s, false);
            byok_gfx_round_rect(x + 5 * s, y + 12 * s, 16 * s, 8 * s, 4 * s, true);
            byok_gfx_round_rect(x + 5 * s + 1, y + 12 * s + 1, 16 * s - 2, 8 * s - 2, 4 * s, true);
            break;
        case WICON_RAIN:
            byok_gfx_round_rect(x + 3 * s, y + 4 * s, 18 * s, 9 * s, 4 * s, true);
            byok_gfx_round_rect(x + 3 * s + 1, y + 4 * s + 1, 18 * s - 2, 9 * s - 2, 4 * s, true);
            for (int r = 0; r < 3; r++) {
                int rx = x + (7 + r * 5) * s;
                byok_gfx_line(rx, y + 15 * s, rx - 2 * s, y + 21 * s, true);
                byok_gfx_line(rx + 1, y + 15 * s, rx - 2 * s + 1, y + 21 * s, true);
            }
            break;
        case WICON_STORM:
            byok_gfx_fill_round_rect(x + 3 * s, y + 4 * s, 18 * s, 9 * s, 4 * s, true);
            byok_gfx_line(x + 13 * s, y + 13 * s, x + 9 * s, y + 18 * s, true);
            byok_gfx_line(x + 9 * s, y + 18 * s, x + 14 * s, y + 18 * s, true);
            byok_gfx_line(x + 14 * s, y + 18 * s, x + 10 * s, y + 23 * s, true);
            break;
        case WICON_SNOW:
            byok_gfx_round_rect(x + 3 * s, y + 4 * s, 18 * s, 9 * s, 4 * s, true);
            for (int k = 0; k < 3; k++) {
                int sx = x + (6 + k * 6) * s, sy = y + (17 + (k & 1) * 3) * s;
                byok_gfx_fill_rect(sx - s, sy, 2 * s + 1, 2, true);
                byok_gfx_fill_rect(sx, sy - s, 2, 2 * s + 1, true);
            }
            break;
        case WICON_FOG:
            byok_gfx_round_rect(x + 3 * s, y + 4 * s, 18 * s, 8 * s, 4 * s, true);
            byok_gfx_fill_rect(x + 3 * s, y + 15 * s, 18 * s, 2, true);
            byok_gfx_fill_rect(x + 5 * s, y + 19 * s, 15 * s, 2, true);
            break;
        case WICON_CLOUD:
            byok_gfx_round_rect(x + 3 * s, y + 8 * s, 18 * s, 9 * s, 4 * s, true);
            byok_gfx_round_rect(x + 3 * s + 1, y + 8 * s + 1, 18 * s - 2, 9 * s - 2, 4 * s, true);
            break;
        default:
            weather_draw_icon24(x + (24 * s - 24) / 2, y + (24 * s - 24) / 2, ic);
            break;
    }
}

static void draw_bottom_dock(const char *b0, const char *b1, const char *b2, const char *b3) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int y0 = sh - 58;
    byok_gfx_fill_rect(0, y0, sw, 58, false);
    byok_gfx_fill_rect(0, y0, sw, 2, true);
    const char *lbl[4] = {b0, b1, b2, b3};
    int seg = sw / 4;
    for (int i = 0; i < 4; i++) {
        int x0 = i * seg;
        if (i > 0) byok_gfx_vline(x0, y0 + 12, 34, true);
        int tw = byok_gfx_ui_width_s(lbl[i], 2);
        byok_gfx_str_ui_s_max(x0 + (seg - tw) / 2, y0 + 23, lbl[i], x0 + seg - 4, 2, false);
    }
}

static void draw_top_bar(const struct tm *lt, const weather_state_t *wx) {
    int sw = BYOK_LCD_W;
    char hdr[64];
    if (lt->tm_year + 1900 >= 2024) {
        snprintf(hdr, sizeof(hdr), "%04d-%02d-%02d  %s  %s",
                 lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday,
                 wday_str(lt->tm_wday), wx->city[0] ? wx->city : "");
    } else {
        snprintf(hdr, sizeof(hdr), "SYNCING NTP CLOCK...  %s", wx->status);
    }
    byok_gfx_str_ui_s_max(20, 14, hdr, sw - 180, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, wx->wifi_online, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_hline(20, 42, sw - 40, true);
}

static void render_screen(const weather_state_t *wx) {
    time_t utc = 0;
    time(&utc);
    time_t local = utc + (time_t)wx->tz_offset_sec;
    struct tm lt;
    gmtime_r(&local, &lt);

    int h1 = (lt.tm_hour / 10) % 10, h2 = lt.tm_hour % 10;
    int m1 = (lt.tm_min / 10) % 10,  m2 = lt.tm_min % 10;
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    const char *u = wx->use_fahrenheit ? "F" : "C";

    byok_gfx_clear(true);
    draw_top_bar(&lt, wx);

    if (s_view == VIEW_POSTER) {
        // Giant Mechanical Flip Clock Poster!
        int cw = s_landscape ? 168 : 98;
        int ch = s_landscape ? 290 : 210;
        int sc = s_landscape ? 5 : 3;
        int gap = s_landscape ? 14 : 10;
        int cgap = s_landscape ? 34 : 24;
        int tot = cw * 4 + gap * 2 + cgap;
        int x0 = (sw - tot) / 2;
        int y0 = 42 + ((sh - 100) - ch) / 2;

        draw_big_flip_card(x0, y0, cw, ch, h1, sc);
        draw_big_flip_card(x0 + cw + gap, y0, cw, ch, h2, sc);
        int cx = x0 + cw * 2 + gap + cgap / 2;
        byok_gfx_fill_round_rect(cx - 6, y0 + ch / 3, 12, 16, 3, true);
        byok_gfx_fill_round_rect(cx - 6, y0 + (ch * 2) / 3 - 16, 12, 16, 3, true);
        draw_big_flip_card(x0 + cw * 2 + gap + cgap, y0, cw, ch, m1, sc);
        draw_big_flip_card(x0 + cw * 3 + gap * 2 + cgap, y0, cw, ch, m2, sc);

        if (wx->valid) {
            char line[64];
            snprintf(line, sizeof(line), "%s  %d%s  %s  RH %d%%",
                     wx->city, conv_temp(wx->temp_c, wx->use_fahrenheit), u,
                     weather_code_label(wx->wmo, wx->is_day), wx->humidity);
            int tw = byok_gfx_ui_width_s(line, 2);
            byok_gfx_str_ui_s((sw - tw) / 2, y0 + ch + 22, line, 2, false);
        }
    } else if (s_view == VIEW_DESK && !s_landscape) {
        // Portrait 480x800 Complete Desk Dashboard: Big Flip Clock + Current Weather + 3-Day Forecast!
        int cw = 98, ch = 178, gap = 8, cgap = 20;
        int x0 = (sw - (cw * 4 + gap * 2 + cgap)) / 2;
        int y0 = 64;
        draw_big_flip_card(x0, y0, cw, ch, h1, 3);
        draw_big_flip_card(x0 + cw + gap, y0, cw, ch, h2, 3);
        int cx = x0 + cw * 2 + gap + cgap / 2;
        byok_gfx_fill_round_rect(cx - 5, y0 + 56, 10, 14, 3, true);
        byok_gfx_fill_round_rect(cx - 5, y0 + 108, 10, 14, 3, true);
        draw_big_flip_card(x0 + cw * 2 + gap + cgap, y0, cw, ch, m1, 3);
        draw_big_flip_card(x0 + cw * 3 + gap * 2 + cgap, y0, cw, ch, m2, 3);

        // Current Weather Card (y = 272..468)
        byok_gfx_round_rect(24, 272, sw - 48, 196, 10, true);
        if (wx->valid) {
            draw_weather_icon_scaled(44, 310, weather_code_to_icon(wx->wmo, wx->is_day), 4);
            char tstr[20], cond[48], det[64];
            snprintf(tstr, sizeof(tstr), "%d%s", conv_temp(wx->temp_c, wx->use_fahrenheit), u);
            byok_gfx_str7x12_s(170, 304, tstr, 4, false);
            snprintf(cond, sizeof(cond), "%s  (%s)", weather_code_label(wx->wmo, wx->is_day), wx->city);
            byok_gfx_str_ui_s_max(170, 368, cond, sw - 36, 2, false);
            snprintf(det, sizeof(det), "FEELS %d%s  RH %d%%  WIND %.0f KMH",
                     conv_temp(wx->feels_c, wx->use_fahrenheit), u, wx->humidity, wx->wind_kmh);
            byok_gfx_str_ui_s_max(44, 424, det, sw - 36, 2, false);
        } else {
            byok_gfx_str7x12_s(48, 344, wx->status[0] ? wx->status : "Syncing weather...", 2, false);
        }

        // 3-Day Forecast Cards (y = 492..710)
        int card_w = (sw - 48 - 24) / 3;
        for (int i = 0; i < 3; i++) {
            int fx = 24 + i * (card_w + 12);
            byok_gfx_round_rect(fx, 492, card_w, 214, 10, true);
            const char *dl = wx->valid ? date_to_wday_label(wx->days[i].date, i) : "---";
            int dw = byok_gfx_ui_width_s(dl, 2);
            byok_gfx_str_ui_s(fx + (card_w - dw) / 2, 512, dl, 2, false);
            if (wx->valid) {
                draw_weather_icon_scaled(fx + (card_w - 72) / 2, 544, weather_code_to_icon(wx->days[i].wmo, true), 3);
                char hi[16], lo[16];
                snprintf(hi, sizeof(hi), "H %d%s", conv_temp(wx->days[i].t_max, wx->use_fahrenheit), u);
                snprintf(lo, sizeof(lo), "L %d%s", conv_temp(wx->days[i].t_min, wx->use_fahrenheit), u);
                byok_gfx_str_ui_s(fx + (card_w - byok_gfx_ui_width_s(hi, 2)) / 2, 636, hi, 2, false);
                byok_gfx_str_ui_s(fx + (card_w - byok_gfx_ui_width_s(lo, 2)) / 2, 668, lo, 2, false);
            }
        }
    } else {
        // Landscape Desk or Forecast Detail View
        int cw = 100, ch = 186, gap = 8, cgap = 20;
        int lx = 24, ly = 64;
        if (s_landscape && s_view == VIEW_DESK) {
            draw_big_flip_card(lx, ly, cw, ch, h1, 3);
            draw_big_flip_card(lx + cw + gap, ly, cw, ch, h2, 3);
            int cx = lx + cw * 2 + gap + cgap / 2;
            byok_gfx_fill_round_rect(cx - 5, ly + 60, 10, 14, 3, true);
            byok_gfx_fill_round_rect(cx - 5, ly + 112, 10, 14, 3, true);
            draw_big_flip_card(lx + cw * 2 + gap + cgap, ly, cw, ch, m1, 3);
            draw_big_flip_card(lx + cw * 3 + gap * 2 + cgap, ly, cw, ch, m2, 3);

            int rx = lx + cw * 4 + gap * 2 + cgap + 24;
            byok_gfx_round_rect(rx, ly, sw - rx - 24, ch, 10, true);
            if (wx->valid) {
                char tstr[20];
                snprintf(tstr, sizeof(tstr), "%d%s", conv_temp(wx->temp_c, wx->use_fahrenheit), u);
                byok_gfx_str7x12_s(rx + 20, ly + 22, tstr, 4, false);
                byok_gfx_str_ui_s_max(rx + 20, ly + 92, weather_code_label(wx->wmo, wx->is_day), sw - 34, 2, false);
                char det[48];
                snprintf(det, sizeof(det), "RH %d%%  %.0fKMH", wx->humidity, wx->wind_kmh);
                byok_gfx_str_ui_s_max(rx + 20, ly + 128, det, sw - 34, 2, false);
            }
            // Bottom 3-day strip
            int card_w = (sw - 48 - 24) / 3;
            for (int i = 0; i < 3; i++) {
                int fx = 24 + i * (card_w + 12);
                byok_gfx_round_rect(fx, 272, card_w, 128, 10, true);
                if (wx->valid) {
                    byok_gfx_str_ui_s(fx + 18, 290, date_to_wday_label(wx->days[i].date, i), 2, false);
                    draw_weather_icon_scaled(fx + card_w - 86, 296, weather_code_to_icon(wx->days[i].wmo, true), 3);
                    char hl[32];
                    snprintf(hl, sizeof(hl), "%d / %d%s",
                             conv_temp(wx->days[i].t_max, wx->use_fahrenheit),
                             conv_temp(wx->days[i].t_min, wx->use_fahrenheit), u);
                    byok_gfx_str7x12_s(fx + 18, 340, hl, 2, false);
                }
            }
        } else {
            // VIEW_FORECAST detailed weather page
            byok_gfx_round_rect(24, 62, sw - 48, 220, 10, true);
            if (wx->valid) {
                draw_weather_icon_scaled(44, 102, weather_code_to_icon(wx->wmo, wx->is_day), 5);
                char tstr[20], det1[64], det2[64];
                snprintf(tstr, sizeof(tstr), "%d%s", conv_temp(wx->temp_c, wx->use_fahrenheit), u);
                byok_gfx_str7x12_s(190, 92, tstr, 4, false);
                snprintf(det1, sizeof(det1), "%s · %s", wx->city, weather_code_label(wx->wmo, wx->is_day));
                byok_gfx_str_ui_s_max(190, 160, det1, sw - 36, 2, false);
                snprintf(det2, sizeof(det2), "FEELS %d%s  HUMIDITY %d%%  WIND %.1f KMH",
                         conv_temp(wx->feels_c, wx->use_fahrenheit), u, wx->humidity, wx->wind_kmh);
                byok_gfx_str_ui_s_max(44, 238, det2, sw - 36, 2, false);
            } else {
                byok_gfx_str7x12_s(44, 150, wx->status, 2, false);
            }
            for (int i = 0; i < 3; i++) {
                int ry = 304 + i * 134;
                if (ry + 120 > sh - 64) break;
                byok_gfx_round_rect(24, ry, sw - 48, 120, 10, true);
                if (wx->valid) {
                    draw_weather_icon_scaled(40, ry + 24, weather_code_to_icon(wx->days[i].wmo, true), 3);
                    byok_gfx_str7x12_s(130, ry + 24, date_to_wday_label(wx->days[i].date, i), 2, false);
                    byok_gfx_str_ui_s(130, ry + 64, weather_code_label(wx->days[i].wmo, true), 2, false);
                    char hl[24];
                    snprintf(hl, sizeof(hl), "%d / %d%s",
                             conv_temp(wx->days[i].t_max, wx->use_fahrenheit),
                             conv_temp(wx->days[i].t_min, wx->use_fahrenheit), u);
                    byok_gfx_str7x12_s(sw - 178, ry + 44, hl, 2, false);
                }
            }
        }
    }

    draw_bottom_dock("VIEW", "SYNC", s_landscape ? "PORTRAIT" : "LANDSCAPE", "TOMATOS");
    byok_lcd_flush();
}

static void stop_and_exit(void) {
    weather_net_stop();
    byok_sd_unmount();
    byok_return_to_launcher();
}

void app_main(void) {
    byok_power_latch_on();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 20;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    prefs_load();
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(byok_settings_load_dark_mode());
    m5p_lcd_set_landscape(s_landscape);
    byok_buttons_init();
    m5p_touch_init();
    byok_sd_mount();

    // Seed system clock immediately from PaperMono's onboard RX8130CE RTC
    time_t rtc_utc = 0;
    if (rtc_pcf8563_read_utc(&rtc_utc)) {
        struct timeval tv = {.tv_sec = rtc_utc, .tv_usec = 0};
        settimeofday(&tv, NULL);
    }

    weather_net_start();
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;

    weather_state_t wx;
    weather_net_get_state(&wx);
    render_screen(&wx);

    int last_min = -1;
    bool last_valid = wx.valid;
    time_t last_sync_ep = wx.last_sync_epoch;

    for (;;) {
        bool dirty = false;

        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
            if (tev.kind == M5P_TOUCH_SWIPE_LEFT) {
                s_view = (wx_view_t)((s_view + 1) % VIEW_COUNT); prefs_save(); dirty = true;
            } else if (tev.kind == M5P_TOUCH_SWIPE_RIGHT) {
                s_view = (wx_view_t)((s_view + VIEW_COUNT - 1) % VIEW_COUNT); prefs_save(); dirty = true;
            } else if (tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 58) {
                int slot = (tev.x * 4) / sw;
                if (slot == 0) { s_view = (wx_view_t)((s_view + 1) % VIEW_COUNT); prefs_save(); dirty = true; }
                else if (slot == 1) { weather_net_trigger_sync(); byok_gfx_toast("WEATHER", "Syncing NTP & Weather...", ""); dirty = true; }
                else if (slot == 2) {
                    s_landscape = !s_landscape;
                    m5p_lcd_set_landscape(s_landscape);
                    prefs_save();
                    weather_net_get_state(&wx);
                    render_screen(&wx);
                    m5p_lcd_flush_full();
                } else { stop_and_exit(); }
            } else if (tev.kind == M5P_TOUCH_TAP) {
                s_view = (wx_view_t)((s_view + 1) % VIEW_COUNT); prefs_save(); dirty = true;
            }
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER || bev.id == BYOK_BTN_POWER) stop_and_exit();
            else if (bev.id == BYOK_BTN_UP) { s_view = (wx_view_t)((s_view + VIEW_COUNT - 1) % VIEW_COUNT); prefs_save(); dirty = true; }
            else if (bev.id == BYOK_BTN_DOWN) { s_view = (wx_view_t)((s_view + 1) % VIEW_COUNT); prefs_save(); dirty = true; }
            else if (bev.id == BYOK_BTN_EXECUTE) { weather_net_trigger_sync(); dirty = true; }
        }

        weather_net_get_state(&wx);
        time_t utc = 0; time(&utc);
        struct tm lt; time_t loc = utc + (time_t)wx.tz_offset_sec; gmtime_r(&loc, &lt);

        if (lt.tm_min != last_min || wx.valid != last_valid || wx.last_sync_epoch != last_sync_ep) {
            last_min = lt.tm_min;
            last_valid = wx.valid;
            last_sync_ep = wx.last_sync_epoch;
            dirty = true;
        }

        int64_t now_ms = esp_timer_get_time() / 1000LL;
        if ((now_ms - s_last_batt_ms) >= 60000) {
            s_last_batt_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
        }

        if (dirty) render_screen(&wx);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
