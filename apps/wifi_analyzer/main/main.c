// TomatOS 2.4 GHz Wi-Fi Channel Analyzer (04_WiFi_Analyzer.bin)
// Pure passive diagnostic utility using standard ESP-IDF Wi-Fi AP scanning:
//  - View 0 (SPECTRUM):  Classic 2.4 GHz Channel 1..13 bell/trapezoid RSSI spectrum graph + Best Channel
//  - View 1 (CH LOAD):   Per-channel congestion & adjacent-channel interference bar chart (CH 1..13)
//  - View 2 (AP LIST):   Scrollable AP list (SSID, channel, RSSI dBm, security, signal bars)
//  - View 3 (TRACKER):   Fast single-channel live scrolling RSSI waveform for router placement / dead-spot testing
//
// Zero packet injection, zero promiscuous sniffing — 100% read-only diagnostic tool.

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

static const char *TAG = "wifi_analyzer";

#define MAX_APS        32
#define TRACK_HISTORY  156

typedef enum {
    VIEW_SPECTRUM = 0,
    VIEW_LOAD,
    VIEW_LIST,
    VIEW_TRACK,
} analyzer_view_t;

typedef struct {
    char            ssid[33];
    uint8_t         bssid[6];
    uint8_t         channel;     // 1..13
    wifi_second_chan_t second;
    int8_t          rssi;
    wifi_auth_mode_t auth;
} ap_info_t;

static ap_info_t         s_aps[MAX_APS];
static int               s_ap_count = 0;
static int               s_ch_count[14];    // 1..13
static int               s_ch_load[14];     // 1..13 interference score
static int               s_best_ch = 1;     // Best among {1, 6, 11}
static uint32_t          s_scan_seq = 0;
static volatile bool     s_scanning_now = false;
static volatile bool     s_stop_scan = false;

static analyzer_view_t   s_view = VIEW_SPECTRUM;
static int               s_list_sel = 0;
static int               s_list_scroll = 0;

// Single-AP live tracker state
static uint8_t           s_track_bssid[6];
static char              s_track_ssid[33] = "";
static uint8_t           s_track_ch = 1;
static wifi_auth_mode_t  s_track_auth = WIFI_AUTH_OPEN;
static int8_t            s_track_hist[TRACK_HISTORY];
static int               s_track_len = 0;
static int               s_track_cur = -100;
static int               s_track_min = 0;
static int               s_track_max = -120;
static bool              s_track_found = false;

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t      s_scan_task = NULL;
static int               s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;
static int64_t           s_last_batt_ms = 0;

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

static void draw_line(int x0, int y0, int x1, int y1, bool ink) {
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

static void draw_top_strip(const char *left, bool wifi_on) {
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 10, false);

    int x = BYOK_LCD_W - 4;
    bool chg = (s_chg == BYOK_CHG_CHARGING);
    if (s_batt_pct >= 0) {
        char pbuf[16];
        snprintf(pbuf, sizeof(pbuf), "%d%%", s_batt_pct);
        int pw = byok_gfx_ui_width(pbuf);
        x -= pw;
        byok_gfx_str_ui(x, 2, pbuf, false);
        x -= 3;
    } else if (chg) {
        int pw = byok_gfx_ui_width("CHG");
        x -= pw;
        byok_gfx_str_ui(x, 2, "CHG", false);
        x -= 3;
    }
    x -= 15;
    byok_gfx_icon_battery(x, 1, s_batt_pct >= 0 ? s_batt_pct : (chg ? 60 : 0), chg);
    if (chg) x -= 5;
    int ww = wifi_on ? 9 : 10;
    x -= (4 + ww);
    byok_gfx_icon_wifi(x, 1, wifi_on);

    if (left) byok_gfx_str_ui_max(3, 2, left, x - 4, false);
    byok_gfx_hline(0, 10, BYOK_LCD_W, true);
}

static void compute_channel_metrics(void) {
    memset(s_ch_count, 0, sizeof(s_ch_count));
    memset(s_ch_load, 0, sizeof(s_ch_load));

    for (int i = 0; i < s_ap_count; i++) {
        int ch = s_aps[i].channel;
        if (ch < 1 || ch > 13) continue;
        s_ch_count[ch]++;
        int sig = (int)s_aps[i].rssi + 100;
        if (sig < 5) sig = 5;

        // 20 MHz 802.11 channel overlap weights (center ±3 channels)
        static const int w[4] = {100, 75, 45, 18};
        for (int c = 1; c <= 13; c++) {
            int d = abs(c - ch);
            if (d <= 3) {
                s_ch_load[c] += (sig * w[d]) / 100;
            }
        }
    }

    // Recommend cleanest standard non-overlapping channel among {1, 6, 11}
    static const int pref[3] = {1, 6, 11};
    int best = pref[0];
    int best_score = s_ch_load[best];
    for (int k = 1; k < 3; k++) {
        int c = pref[k];
        if (s_ch_load[c] < best_score) {
            best_score = s_ch_load[c];
            best = c;
        }
    }
    s_best_ch = best;
}

static void wifi_radio_init(void) {
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "netif: %d", e);
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "evloop: %d", e);
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
}

static void scan_worker_task(void *arg) {
    (void)arg;
    while (!s_stop_scan) {
        analyzer_view_t cur_view = s_view;
        uint8_t fast_ch = (cur_view == VIEW_TRACK) ? s_track_ch : 0;

        wifi_scan_config_t sc = {
            .ssid = NULL,
            .bssid = NULL,
            .channel = fast_ch,
            .show_hidden = true,
            .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        };
        if (fast_ch > 0) {
            sc.scan_time.active.min = 60;
            sc.scan_time.active.max = 120;
        } else {
            sc.scan_time.active.min = 80;
            sc.scan_time.active.max = 150;
        }

        s_scanning_now = true;
        esp_err_t sr = esp_wifi_scan_start(&sc, true);
        s_scanning_now = false;
        if (s_stop_scan) break;

        if (sr == ESP_OK) {
            uint16_t n = 0;
            esp_wifi_scan_get_ap_num(&n);
            if (n > MAX_APS) n = MAX_APS;
            wifi_ap_record_t *recs = n ? calloc(n, sizeof(wifi_ap_record_t)) : NULL;
            if (recs) {
                esp_wifi_scan_get_ap_records(&n, recs);
            }

            if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
            if (fast_ch > 0) {
                // Single-channel fast RSSI tracker update
                bool found = false;
                int8_t best_r = -100;
                for (int i = 0; i < n; i++) {
                    if (memcmp(recs[i].bssid, s_track_bssid, 6) == 0 ||
                        (s_track_ssid[0] && strcmp((const char *)recs[i].ssid, s_track_ssid) == 0)) {
                        if (!found || recs[i].rssi > best_r) {
                            best_r = recs[i].rssi;
                            found = true;
                        }
                    }
                }
                s_track_found = found;
                int8_t sample = found ? best_r : -100;
                s_track_cur = sample;
                if (found) {
                    if (s_track_min == 0 || sample < s_track_min) s_track_min = sample;
                    if (sample > s_track_max) s_track_max = sample;
                }
                if (s_track_len < TRACK_HISTORY) {
                    s_track_hist[s_track_len++] = sample;
                } else {
                    memmove(s_track_hist, s_track_hist + 1, TRACK_HISTORY - 1);
                    s_track_hist[TRACK_HISTORY - 1] = sample;
                }
            } else {
                // Full 2.4 GHz channel 1..13 scan (records are sorted by RSSI descending)
                s_ap_count = 0;
                for (int i = 0; i < n && s_ap_count < MAX_APS; i++) {
                    if (recs[i].primary < 1 || recs[i].primary > 13) continue;
                    ap_info_t *a = &s_aps[s_ap_count++];
                    if (recs[i].ssid[0]) {
                        snprintf(a->ssid, sizeof(a->ssid), "%s", (const char *)recs[i].ssid);
                    } else {
                        snprintf(a->ssid, sizeof(a->ssid), "<hidden>");
                    }
                    memcpy(a->bssid, recs[i].bssid, 6);
                    a->channel = recs[i].primary;
                    a->second  = recs[i].second;
                    a->rssi    = recs[i].rssi;
                    a->auth    = recs[i].authmode;
                }
                compute_channel_metrics();
                if (s_list_sel >= s_ap_count) s_list_sel = s_ap_count > 0 ? s_ap_count - 1 : 0;
            }
            s_scan_seq++;
            if (s_lock) xSemaphoreGive(s_lock);
            free(recs);
        }

        // Fast ~450ms cadence in Tracker mode, calm ~1.6s cadence in full spectrum mode
        int wait_slices = (s_view == VIEW_TRACK) ? 9 : 32;
        for (int w = 0; w < wait_slices && !s_stop_scan; w++) {
            // Wake immediately if user switched into or out of tracker mode
            if ((s_view == VIEW_TRACK) != (fast_ch > 0)) break;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    s_scan_task = NULL;
    vTaskDelete(NULL);
}

static inline int ch_to_x(int ch) {
    // Channels 1..13 mapped cleanly across x = 24..228 (17 px per channel)
    return 24 + (ch - 1) * 17;
}

static inline int rssi_to_y(int rssi, int y_top, int y_bot) {
    if (rssi > -30) rssi = -30;
    if (rssi < -95) rssi = -95;
    return y_top + ((-30 - rssi) * (y_bot - y_top)) / 65;
}

static void draw_ch_axis(int best_ch) {
    byok_gfx_hline(16, 68, 222, true);
    for (int ch = 1; ch <= 13; ch++) {
        int cx = ch_to_x(ch);
        byok_gfx_pixel(cx, 69, true);
        char lbl[4];
        snprintf(lbl, sizeof(lbl), "%d", ch);
        int lw = (ch >= 10) ? 8 : 4;
        int lx = cx - lw / 2;
        if (ch == best_ch) {
            byok_gfx_fill_round_rect(lx - 2, 71, lw + 3, 8, 1, true);
            byok_gfx_str4x6(lx, 72, lbl, true);
        } else {
            byok_gfx_str4x6(lx, 72, lbl, false);
        }
    }
}

static void render_spectrum(void) {
    byok_gfx_clear(true);

    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    char hdr[48];
    if (s_scan_seq == 0) {
        snprintf(hdr, sizeof(hdr), "WIFI SPECTRUM  Scanning...");
    } else {
        snprintf(hdr, sizeof(hdr), "SPECTRUM  %d APs  Best:CH%d", s_ap_count, s_best_ch);
    }
    draw_top_strip(hdr, s_scan_seq > 0 || s_scanning_now);

    const int y_top = 13, y_bot = 68;
    // Left dBm axis + subtle dotted gridlines
    byok_gfx_vline(16, y_top, y_bot - y_top + 1, true);
    static const int ticks[3] = {-40, -65, -90};
    for (int t = 0; t < 3; t++) {
        int ty = rssi_to_y(ticks[t], y_top, y_bot);
        char tb[8];
        snprintf(tb, sizeof(tb), "%d", ticks[t]);
        byok_gfx_str4x6(1, ty - 2, tb, false);
        for (int x = 18; x < 238; x += 4) byok_gfx_pixel(x, ty, true);
    }

    // Draw overlapping 20 MHz channel trapezoids (weakest first so strongest sit cleanly on top)
    int label_xs[4];
    int label_cnt = 0;

    for (int i = s_ap_count - 1; i >= 0; i--) {
        int ch = s_aps[i].channel;
        int cx = ch_to_x(ch);
        int half_bot = 28; // ~1.65 channels skirt width
        int half_top = 12; // flat crest
        if (s_aps[i].second == WIFI_SECOND_CHAN_ABOVE) { cx += 17; half_bot = 42; half_top = 24; }
        else if (s_aps[i].second == WIFI_SECOND_CHAN_BELOW) { cx -= 17; half_bot = 42; half_top = 24; }

        int py = rssi_to_y(s_aps[i].rssi, y_top, y_bot);
        int x0 = cx - half_bot;
        int x1 = cx - half_top;
        int x2 = cx + half_top;
        int x3 = cx + half_bot;
        if (x0 < 17) x0 = 17;
        if (x1 < 17) x1 = 17;
        if (x2 > 238) x2 = 238;
        if (x3 > 238) x3 = 238;

        draw_line(x0, y_bot, x1, py, true);
        if (x2 > x1) byok_gfx_hline(x1, py, x2 - x1 + 1, true);
        draw_line(x2, py, x3, y_bot, true);
    }

    // Label up to 3 strongest AP peaks without overlapping each other
    for (int i = 0; i < s_ap_count && label_cnt < 3; i++) {
        int cx = ch_to_x(s_aps[i].channel);
        bool clash = false;
        for (int k = 0; k < label_cnt; k++) {
            if (abs(cx - label_xs[k]) < 46) { clash = true; break; }
        }
        if (clash) continue;
        int py = rssi_to_y(s_aps[i].rssi, y_top, y_bot);
        char tag[10];
        snprintf(tag, sizeof(tag), "%.8s", s_aps[i].ssid);
        int tw = (int)strlen(tag) * 4;
        int lx = cx - tw / 2;
        if (lx < 18) lx = 18;
        if (lx + tw > 238) lx = 238 - tw;
        int ly = py - 7;
        if (ly < 12) ly = py + 2;
        byok_gfx_fill_rect(lx - 1, ly - 1, tw + 2, 7, false);
        byok_gfx_str4x6(lx, ly, tag, false);
        label_xs[label_cnt++] = cx;
    }

    draw_ch_axis(s_best_ch);
    if (s_lock) xSemaphoreGive(s_lock);
    byok_lcd_flush();
}

static void render_load(void) {
    byok_gfx_clear(true);
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "CH LOAD   Best:CH%d  (%d APs)", s_best_ch, s_ap_count);
    draw_top_strip(hdr, s_scan_seq > 0 || s_scanning_now);

    int max_load = 60;
    for (int ch = 1; ch <= 13; ch++) {
        if (s_ch_load[ch] > max_load) max_load = s_ch_load[ch];
    }

    const int y_top = 20, y_bot = 67;
    byok_gfx_hline(16, 68, 222, true);
    for (int ch = 1; ch <= 13; ch++) {
        int cx = ch_to_x(ch);
        int bh = (s_ch_load[ch] * (y_bot - y_top)) / max_load;
        if (bh > y_bot - y_top) bh = y_bot - y_top;
        if (s_ch_load[ch] > 0 && bh < 2) bh = 2;

        int bx = cx - 5;
        if (bh > 0) {
            if (ch == s_best_ch) {
                // Hollow crisp bar for recommended cleanest channel
                byok_gfx_rect(bx, y_bot - bh, 11, bh + 1, true);
            } else {
                byok_gfx_fill_round_rect(bx, y_bot - bh, 11, bh + 1, 1, true);
            }
        }
        // Print AP count right above bar if >= 1
        if (s_ch_count[ch] > 0) {
            char nb[16];
            snprintf(nb, sizeof(nb), "%d", s_ch_count[ch]);
            int nw = (int)strlen(nb) * 4;
            int ny = y_bot - bh - 7;
            if (ny < 12) ny = 12;
            byok_gfx_str4x6(cx - nw / 2, ny, nb, false);
        }
    }

    // Small legend on far left
    byok_gfx_str4x6(2, 16, "HI", false);
    byok_gfx_str4x6(2, 60, "LO", false);
    draw_ch_axis(s_best_ch);

    if (s_lock) xSemaphoreGive(s_lock);
    byok_lcd_flush();
}

static void draw_sig_bars(int x, int y, int rssi) {
    int bars = (rssi >= -55) ? 4 : (rssi >= -68) ? 3 : (rssi >= -80) ? 2 : 1;
    for (int b = 0; b < 4; b++) {
        int bh = 2 + b * 2;
        int bx = x + b * 3;
        int by = y + (8 - bh);
        if (b < bars) byok_gfx_fill_rect(bx, by, 2, bh, true);
        else byok_gfx_pixel(bx, y + 7, true);
    }
}

static void render_list(void) {
    byok_gfx_clear(true);
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "AP LIST (%d)  Best:CH%d", s_ap_count, s_best_ch);
    draw_top_strip(hdr, s_scan_seq > 0 || s_scanning_now);

    if (s_ap_count == 0) {
        byok_gfx_str_ui(12, 28, "Scanning 2.4GHz networks...", false);
    } else {
        const int vis = 5;
        if (s_list_sel >= s_ap_count) s_list_sel = s_ap_count - 1;
        if (s_list_sel < 0) s_list_sel = 0;
        if (s_list_sel < s_list_scroll) s_list_scroll = s_list_sel;
        if (s_list_sel >= s_list_scroll + vis) s_list_scroll = s_list_sel - vis + 1;

        for (int row = 0; row < vis; row++) {
            int idx = s_list_scroll + row;
            if (idx >= s_ap_count) break;
            int y = 14 + row * 10;
            const ap_info_t *a = &s_aps[idx];

            char meta[28];
            snprintf(meta, sizeof(meta), "C%-2d %ddB %s", a->channel, (int)a->rssi, auth_short(a->auth));
            int mx = 220 - byok_gfx_ui_width(meta);
            if (mx < 110) mx = 110;

            byok_gfx_str_ui_max(8, y, a->ssid, mx - 5, false);
            byok_gfx_str_ui(mx, y, meta, false);
            draw_sig_bars(222, y - 1, a->rssi);

            if (idx == s_list_sel) {
                int pw = byok_gfx_ui_width(a->ssid) + 9;
                int max_pw = (mx - 4) - 4;
                if (pw > max_pw) pw = max_pw;
                if (pw < 18) pw = 18;
                byok_gfx_invert_round_rect(4, y - 2, pw, 9, 2);
            }
        }
        byok_gfx_scrollbar(236, 13, 52, s_ap_count, vis, s_list_scroll);
    }

    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 71, "UP/DN:Pick   EXEC:Track RSSI   PWR:Spectrum", BYOK_LCD_W - 4, false);

    if (s_lock) xSemaphoreGive(s_lock);
    byok_lcd_flush();
}

static void render_track(void) {
    byok_gfx_clear(true);
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    char hdr[52];
    snprintf(hdr, sizeof(hdr), "TRACK %.16s CH%d", s_track_ssid, s_track_ch);
    draw_top_strip(hdr, s_scan_seq > 0 || s_scanning_now);

    // Left waveform box (x = 4..164, y = 14..66)
    const int gx0 = 6, gx1 = 162, gy0 = 14, gy1 = 66;
    byok_gfx_round_rect(gx0 - 2, gy0 - 1, (gx1 - gx0) + 4, (gy1 - gy0) + 3, 2, true);
    // Subtle reference lines at -50 and -75 dBm
    int y50 = rssi_to_y(-50, gy0, gy1);
    int y75 = rssi_to_y(-75, gy0, gy1);
    for (int x = gx0 + 1; x < gx1; x += 4) {
        byok_gfx_pixel(x, y50, true);
        byok_gfx_pixel(x, y75, true);
    }

    if (s_track_len >= 2) {
        int x_start = gx1 - s_track_len;
        for (int i = 1; i < s_track_len; i++) {
            int px0 = x_start + i - 1;
            int px1 = x_start + i;
            if (px0 < gx0) continue;
            int py0 = rssi_to_y(s_track_hist[i - 1], gy0, gy1);
            int py1 = rssi_to_y(s_track_hist[i], gy0, gy1);
            draw_line(px0, py0, px1, py1, true);
        }
    }

    // Right live readout panel (x = 168..238)
    char db_s[16];
    if (s_track_found) snprintf(db_s, sizeof(db_s), "%d", s_track_cur);
    else snprintf(db_s, sizeof(db_s), "---");
    byok_gfx_str7x12(170, 15, db_s, false);
    byok_gfx_str_ui(170 + (int)strlen(db_s) * 7 + 2, 20, "dBm", false);

    const char *qual = !s_track_found ? "LOST" :
                       (s_track_cur >= -55) ? "EXCELLENT" :
                       (s_track_cur >= -67) ? "GOOD" :
                       (s_track_cur >= -78) ? "FAIR" : "WEAK";
    byok_gfx_str_ui(170, 31, qual, false);

    char stat1[24], stat2[24];
    if (s_track_min != 0) {
        snprintf(stat1, sizeof(stat1), "Hi: %d dBm", s_track_max);
        snprintf(stat2, sizeof(stat2), "Lo: %d dBm", s_track_min);
    } else {
        snprintf(stat1, sizeof(stat1), "Hi: --");
        snprintf(stat2, sizeof(stat2), "Lo: --");
    }
    byok_gfx_str_ui(170, 43, stat1, false);
    byok_gfx_str_ui(170, 52, stat2, false);
    byok_gfx_str_ui(170, 61, auth_short(s_track_auth), false);

    byok_gfx_hline(0, 69, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 72, "UP/DN:Next AP   EXEC:Reset   PWR:Back", BYOK_LCD_W - 4, false);

    if (s_lock) xSemaphoreGive(s_lock);
    byok_lcd_flush();
}

static void start_tracking_index(int idx) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= 0 && idx < s_ap_count) {
        const ap_info_t *a = &s_aps[idx];
        memcpy(s_track_bssid, a->bssid, 6);
        snprintf(s_track_ssid, sizeof(s_track_ssid), "%s", a->ssid);
        s_track_ch = a->channel;
        s_track_auth = a->auth;
        s_track_len = 0;
        s_track_hist[s_track_len++] = a->rssi;
        s_track_cur = a->rssi;
        s_track_min = a->rssi;
        s_track_max = a->rssi;
        s_track_found = true;
    }
    if (s_lock) xSemaphoreGive(s_lock);
}

static void render_current(void) {
    switch (s_view) {
        case VIEW_SPECTRUM: render_spectrum(); break;
        case VIEW_LOAD:     render_load(); break;
        case VIEW_LIST:     render_list(); break;
        case VIEW_TRACK:    render_track(); break;
    }
}

static void stop_and_exit(bool power_off) {
    s_stop_scan = true;
    esp_wifi_scan_stop();
    for (int i = 0; i < 25 && s_scan_task != NULL; i++) vTaskDelay(pdMS_TO_TICKS(40));
    esp_wifi_stop();
    esp_wifi_deinit();
    if (power_off) byok_power_off();
    else byok_return_to_launcher();
}

void app_main(void) {
    byok_power_latch_on();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 50;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    byok_backlight_set(bl);

    byok_led_init();
    byok_led_set(BYOK_LED_BREATHE, 0, 22, 18);
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();

    s_lock = xSemaphoreCreateMutex();
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;

    render_current();

    wifi_radio_init();
    xTaskCreatePinnedToCore(scan_worker_task, "wf_scan", 6144, NULL, 4, &s_scan_task, 0);
    ESP_LOGI(TAG, "2.4GHz Wi-Fi Analyzer started");

    uint32_t last_seq = 0;
    bool last_scanning = false;

    for (;;) {
        bool dirty = false;
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                stop_and_exit(false);
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                stop_and_exit(true);
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                byok_backlight_cycle();
                byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                if (s_view == VIEW_TRACK) {
                    s_view = VIEW_LIST;
                    dirty = true;
                } else if (s_view == VIEW_LIST) {
                    s_view = VIEW_SPECTRUM;
                    dirty = true;
                } else {
                    stop_and_exit(false);
                }
            } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                if (s_view == VIEW_SPECTRUM) s_view = VIEW_LOAD;
                else if (s_view == VIEW_LOAD) s_view = VIEW_SPECTRUM;
                else if (s_view == VIEW_LIST && s_ap_count > 0) {
                    s_list_sel = (s_list_sel + s_ap_count - 1) % s_ap_count;
                } else if (s_view == VIEW_TRACK && s_ap_count > 0) {
                    s_list_sel = (s_list_sel + s_ap_count - 1) % s_ap_count;
                    start_tracking_index(s_list_sel);
                }
                dirty = true;
            } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                if (s_view == VIEW_SPECTRUM) s_view = VIEW_LOAD;
                else if (s_view == VIEW_LOAD) s_view = VIEW_SPECTRUM;
                else if (s_view == VIEW_LIST && s_ap_count > 0) {
                    s_list_sel = (s_list_sel + 1) % s_ap_count;
                } else if (s_view == VIEW_TRACK && s_ap_count > 0) {
                    s_list_sel = (s_list_sel + 1) % s_ap_count;
                    start_tracking_index(s_list_sel);
                }
                dirty = true;
            } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                if (s_view == VIEW_SPECTRUM || s_view == VIEW_LOAD) {
                    s_view = VIEW_LIST;
                    dirty = true;
                } else if (s_view == VIEW_LIST && s_ap_count > 0) {
                    start_tracking_index(s_list_sel);
                    s_view = VIEW_TRACK;
                    dirty = true;
                } else if (s_view == VIEW_TRACK) {
                    start_tracking_index(s_list_sel);
                    dirty = true;
                }
            }
        }

        int64_t now_ms = esp_timer_get_time() / 1000LL;
        if ((now_ms - s_last_batt_ms) >= 10000) {
            s_last_batt_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }

        if (s_scan_seq != last_seq || s_scanning_now != last_scanning) {
            last_seq = s_scan_seq;
            last_scanning = s_scanning_now;
            dirty = true;
        }

        if (dirty) render_current();
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
