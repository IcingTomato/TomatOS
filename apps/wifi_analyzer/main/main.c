// TomatOS Paper 2.4 GHz Wi-Fi Channel Analyzer (04_WiFi_Analyzer.bin)
// Built for PaperMono-Lite 480x800 E-Ink:
//  - Top Half: Giant 440x280 2.4 GHz Channel 1..13 Spectrum Trapezoid Graph + Best Channel Badge (1/6/11)
//  - Middle:   Channel Congestion Bar Chart (CH 1..13) OR Full AP List (toggle via VIEW button/swipe)
//  - Pure passive read-only AP scanner; updates screen cleanly after each completed scan (~5s)

#include "byok_bsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define MAX_APS 32

typedef struct {
    char             ssid[33];
    uint8_t          bssid[6];
    uint8_t          channel;
    int8_t           rssi;
    wifi_auth_mode_t auth;
} ap_info_t;

static ap_info_t           s_aps[MAX_APS];
static int                 s_ap_count = 0;
static int                 s_ch_load[14];
static int                 s_best_ch = 1;
static uint32_t            s_scan_seq = 0;
static volatile bool       s_stop = false;
static volatile bool       s_trigger_now = true;
static int                 s_view = 0; // 0 = Spectrum + AP Table, 1 = Channel Load + Full AP Table
static int                 s_scroll = 0;
static SemaphoreHandle_t   s_lock = NULL;
static int                 s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;

static const char *auth_short(wifi_auth_mode_t m) {
    switch (m) {
        case WIFI_AUTH_OPEN:            return "OPEN";
        case WIFI_AUTH_WEP:             return "WEP";
        case WIFI_AUTH_WPA_PSK:         return "WPA";
        case WIFI_AUTH_WPA2_PSK:        return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA2";
        case WIFI_AUTH_WPA3_PSK:        return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK:   return "W2/3";
        case WIFI_AUTH_WPA2_ENTERPRISE: return "EAP";
        default:                        return "SEC";
    }
}

static int cmp_ap_rssi(const void *a, const void *b) {
    return (int)((const ap_info_t *)b)->rssi - (int)((const ap_info_t *)a)->rssi;
}

static void scan_task(void *arg) {
    (void)arg;
    wifi_ap_record_t *recs = calloc(MAX_APS, sizeof(wifi_ap_record_t));
    while (!s_stop) {
        wifi_scan_config_t cfg = {
            .ssid = NULL, .bssid = NULL, .channel = 0,
            .show_hidden = true, .scan_type = WIFI_SCAN_TYPE_ACTIVE,
            .scan_time.active = {.min = 60, .max = 120},
        };
        if (esp_wifi_scan_start(&cfg, true) == ESP_OK && recs) {
            uint16_t num = MAX_APS;
            if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_ap_count = num;
                memset(s_ch_load, 0, sizeof(s_ch_load));
                for (int i = 0; i < num; i++) {
                    snprintf(s_aps[i].ssid, sizeof(s_aps[i].ssid), "%s",
                             recs[i].ssid[0] ? (const char *)recs[i].ssid : "<hidden>");
                    memcpy(s_aps[i].bssid, recs[i].bssid, 6);
                    s_aps[i].channel = (recs[i].primary >= 1 && recs[i].primary <= 13) ? recs[i].primary : 1;
                    s_aps[i].rssi = recs[i].rssi;
                    s_aps[i].auth = recs[i].authmode;
                    int strength = (int)recs[i].rssi + 100;
                    if (strength < 5) strength = 5;
                    for (int ch = 1; ch <= 13; ch++) {
                        int d = abs(ch - (int)s_aps[i].channel);
                        if (d == 0)      s_ch_load[ch] += strength;
                        else if (d == 1) s_ch_load[ch] += (strength * 7) / 10;
                        else if (d == 2) s_ch_load[ch] += (strength * 3) / 10;
                    }
                }
                qsort(s_aps, (size_t)s_ap_count, sizeof(ap_info_t), cmp_ap_rssi);
                int best = 1;
                int cands[3] = {1, 6, 11};
                for (int k = 1; k < 3; k++) if (s_ch_load[cands[k]] < s_ch_load[best]) best = cands[k];
                s_best_ch = best;
                s_scan_seq++;
                xSemaphoreGive(s_lock);
            }
        }
        s_trigger_now = false;
        for (int i = 0; i < 60 && !s_stop && !s_trigger_now; i++) vTaskDelay(pdMS_TO_TICKS(100));
    }
    free(recs);
    vTaskDelete(NULL);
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

static void render_screen(void) {
    int sw = BYOK_LCD_W;
    byok_gfx_clear(true);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int ap_cnt = s_ap_count, best_ch = s_best_ch;
    ap_info_t aps[MAX_APS];
    int load[14];
    memcpy(aps, s_aps, sizeof(aps));
    memcpy(load, s_ch_load, sizeof(load));
    xSemaphoreGive(s_lock);

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "2.4G WI-FI  AP:%d  BEST:CH%d", ap_cnt, best_ch);
    byok_gfx_str_ui_s_max(16, 14, hdr, sw - 176, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, false, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_hline(16, 42, sw - 32, true);

    // Top Chart Box (y = 54..330)
    int gx0 = 46, gy0 = 60, gw = sw - 68, gh = 236;
    byok_gfx_rect(gx0, gy0, gw, gh, true);

    if (s_view == 0) {
        // 2.4 GHz Channel Spectrum Trapezoid Graph (-30 dBm top .. -95 dBm bottom)
        const int db_ticks[4] = {-30, -50, -70, -90};
        for (int t = 0; t < 4; t++) {
            int ty = gy0 + ((t) * (gh - 20)) / 3 + 10;
            char lbl[8]; snprintf(lbl, sizeof(lbl), "%d", db_ticks[t]);
            byok_gfx_str4x6(14, ty - 3, lbl, false);
            for (int px = gx0 + 2; px < gx0 + gw - 2; px += 6) byok_gfx_pixel(px, ty, true);
        }
        int step = gw / 15;
        for (int ch = 1; ch <= 13; ch++) {
            int cx = gx0 + step * (ch + 1);
            char cs[4]; snprintf(cs, sizeof(cs), "%d", ch);
            byok_gfx_str_ui_s(cx - (ch >= 10 ? 8 : 4), gy0 + gh + 8, cs, 2, (ch == best_ch));
        }
        // Plot top 14 APs as crisp 22 MHz trapezoids
        int lim = (ap_cnt < 14) ? ap_cnt : 14;
        for (int i = lim - 1; i >= 0; i--) {
            int rssi = aps[i].rssi;
            if (rssi > -30) rssi = -30;
            if (rssi < -95) rssi = -95;
            int top_y = gy0 + 10 + ((-30 - rssi) * (gh - 20)) / 65;
            int base_y = gy0 + gh - 2;
            int cx = gx0 + step * (aps[i].channel + 1);
            int half_b = step * 2;
            int half_t = step;
            int lx = cx - half_b; if (lx < gx0 + 1) lx = gx0 + 1;
            int rx = cx + half_b; if (rx > gx0 + gw - 2) rx = gx0 + gw - 2;
            byok_gfx_line(lx, base_y, cx - half_t, top_y, true);
            byok_gfx_line(cx - half_t, top_y, cx + half_t, top_y, true);
            byok_gfx_line(cx + half_t, top_y, rx, base_y, true);
            if (i < 6) {
                char tag[10]; snprintf(tag, sizeof(tag), "%.8s", aps[i].ssid);
                byok_gfx_str4x6(cx - half_t, top_y - 8, tag, false);
            }
        }
    } else {
        // Channel Congestion Load Bar Chart (CH 1..13)
        int max_l = 60;
        for (int ch = 1; ch <= 13; ch++) if (load[ch] > max_l) max_l = load[ch];
        int bar_slot = gw / 13;
        for (int ch = 1; ch <= 13; ch++) {
            int bx = gx0 + (ch - 1) * bar_slot + 4;
            int bh = (load[ch] * (gh - 24)) / max_l;
            if (bh < 2 && load[ch] > 0) bh = 2;
            int by = gy0 + gh - 2 - bh;
            if (ch == best_ch) byok_gfx_rect(bx, by, bar_slot - 8, bh, true);
            else               byok_gfx_fill_rect(bx, by, bar_slot - 8, bh, true);
            char cs[4]; snprintf(cs, sizeof(cs), "%d", ch);
            byok_gfx_str_ui_s(bx + 2, gy0 + gh + 8, cs, 2, (ch == best_ch));
        }
    }

    // Bottom Half: Scrollable Access Point Table (y = 334..734)
    byok_gfx_str_ui_s(18, 336, "SSID", 2, false);
    byok_gfx_str_ui_s(268, 336, "CH", 2, false);
    byok_gfx_str_ui_s(322, 336, "SEC", 2, false);
    byok_gfx_str_ui_s(398, 336, "RSSI", 2, false);
    byok_gfx_hline(16, 356, sw - 32, true);

    const int vis = 9;
    if (s_scroll > ap_cnt - vis) s_scroll = (ap_cnt > vis) ? (ap_cnt - vis) : 0;
    if (s_scroll < 0) s_scroll = 0;

    for (int r = 0; r < vis; r++) {
        int idx = s_scroll + r;
        if (idx >= ap_cnt) break;
        const ap_info_t *a = &aps[idx];
        int ry = 362 + r * 41;
        byok_gfx_str_ui_s_max(18, ry + 10, a->ssid, 258, 2, false);
        char chs[8], rssis[12];
        snprintf(chs, sizeof(chs), "%2d", a->channel);
        snprintf(rssis, sizeof(rssis), "%ddB", a->rssi);
        byok_gfx_str_ui_s(268, ry + 10, chs, 2, false);
        byok_gfx_str_ui_s(322, ry + 10, auth_short(a->auth), 2, false);
        byok_gfx_str_ui_s(394, ry + 10, rssis, 2, false);
        for (int px = 18; px < sw - 18; px += 4) byok_gfx_pixel(px, ry + 39, true);
    }

    draw_bottom_dock(s_view == 0 ? "LOAD BAR" : "SPECTRUM", "SCAN NOW", "NEXT PG", "TOMATOS");
    byok_lcd_flush();
}

static void stop_and_exit(void) {
    s_stop = true;
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_wifi_stop();
    esp_wifi_deinit();
    byok_return_to_launcher();
}

void app_main(void) {
    byok_power_latch_on();
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 20; uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(byok_settings_load_dark_mode());
    byok_buttons_init();
    m5p_touch_init();

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&wcfg);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();

    s_lock = xSemaphoreCreateMutex();
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();

    byok_gfx_toast("WI-FI ANALYZER", "Scanning 2.4 GHz Channels 1-13...", "");
    xTaskCreatePinnedToCore(scan_task, "wf_scan", 4096, NULL, 4, NULL, 0);

    uint32_t last_seq = 0;
    for (;;) {
        bool dirty = false;
        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
            if (tev.kind == M5P_TOUCH_SWIPE_LEFT || tev.kind == M5P_TOUCH_SWIPE_RIGHT) {
                s_view ^= 1; dirty = true;
            } else if (tev.kind == M5P_TOUCH_SWIPE_UP) {
                s_scroll += 9; dirty = true;
            } else if (tev.kind == M5P_TOUCH_SWIPE_DOWN) {
                s_scroll -= 9; if (s_scroll < 0) s_scroll = 0; dirty = true;
            } else if (tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 58) {
                int slot = (tev.x * 4) / sw;
                if (slot == 0) { s_view ^= 1; dirty = true; }
                else if (slot == 1) { s_trigger_now = true; }
                else if (slot == 2) { s_scroll = (s_scroll + 9 >= s_ap_count) ? 0 : (s_scroll + 9); dirty = true; }
                else { stop_and_exit(); }
            }
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER || bev.id == BYOK_BTN_POWER) stop_and_exit();
            else if (bev.id == BYOK_BTN_UP || bev.id == BYOK_BTN_DOWN) { s_view ^= 1; dirty = true; }
            else if (bev.id == BYOK_BTN_EXECUTE) { s_trigger_now = true; }
        }

        if (s_scan_seq != last_seq) {
            last_seq = s_scan_seq;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }
        if (dirty) render_screen();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
