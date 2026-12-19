// TomatOS Flip Clock & ESP32 Weather Station (02_Flip_Weather.bin)
// - 3 switchable views (UP/DOWN):
//     0: Classic Desk Flip Clock (HH:MM) + Live Weather Station
//     1: Full-Screen Mechanical Flip Clock (HH:MM:SS, seconds flip every second!)
//     2: 3-Day Weather Forecast Station
// - Authentic 3D mechanical fold-down flip animation @ 35 FPS over 1 MHz HW I2C
// - Onboard PCF8563 hardware RTC for instant offline time + periodic Wi-Fi NTP/Weather duty cycle
// - Controls: UP/DOWN = switch view, EXEC = sync now, LIGHT = backlight, PWR or LIGHT+EXEC = TomatOS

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

#define VIEW_NVS_NS "byok_wx"
#define FLIP_DUR_S  0.26f

typedef enum {
    VIEW_DESK = 0,     // HH:MM mechanical flip cards + Live Weather panel
    VIEW_FULL_CLK = 1, // HH:MM:SS full-screen 6-card mechanical flip clock
    VIEW_FORECAST = 2, // 3-day ESP32 weather forecast station
    VIEW_COUNT = 3,
} wx_view_t;

typedef struct {
    int   old_d;
    int   cur_d;
    float prog; // 0.0 -> 1.0 (1.0 = settled)
} flip_slot_t;

static flip_slot_t s_slots[6]; // H1, H2, M1, M2, S1, S2
static wx_view_t   s_view = VIEW_DESK;
static int         s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;
static int64_t     s_last_batt_ms = 0;

static void load_saved_view(void) {
    nvs_handle_t h;
    if (nvs_open(VIEW_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "view", &v) == ESP_OK && v < VIEW_COUNT) s_view = (wx_view_t)v;
        nvs_close(h);
    }
}

static void save_view(wx_view_t v) {
    nvs_handle_t h;
    if (nvs_open(VIEW_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "view", (uint8_t)v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int conv_temp(float c, bool fahr) {
    float v = fahr ? (c * 9.0f / 5.0f + 32.0f) : c;
    return (int)lroundf(v);
}

static const char *wday_str(int wday) {
    static const char *W[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    return (wday >= 0 && wday < 7) ? W[wday] : "---";
}

// Compute weekday (0=Sun..6=Sat) from "YYYY-MM-DD"
static const char *date_to_wday_label(const char *iso, int idx) {
    if (idx == 0) return "TODAY";
    int y = 0, m = 0, d = 0;
    if (sscanf(iso, "%d-%d-%d", &y, &m, &d) != 3) return (idx == 1) ? "TMRW" : "DAY+2";
    // Sakamoto's algorithm
    static const int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    int wd = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
    return wday_str(wd);
}

static void format_sync_age(const weather_state_t *wx, time_t now_utc, char *out, size_t sz) {
    if (wx->syncing) {
        snprintf(out, sz, "%s", wx->status);
        return;
    }
    if (!wx->valid || wx->last_sync_epoch <= 0 || now_utc < wx->last_sync_epoch) {
        snprintf(out, sz, "%s", wx->status[0] ? wx->status : "Wait");
        return;
    }
    long diff_m = (long)((now_utc - wx->last_sync_epoch) / 60);
    if (diff_m < 1) snprintf(out, sz, "Just now");
    else if (diff_m < 60) snprintf(out, sz, "%ldm ago", diff_m);
    else snprintf(out, sz, "%ldh ago", diff_m / 60);
}

static void get_local_tm(int tz_offset_sec, struct tm *out_tm, time_t *out_utc) {
    time_t utc = 0;
    time(&utc);
    if (out_utc) *out_utc = utc;
    time_t local = utc + (time_t)tz_offset_sec;
    gmtime_r(&local, out_tm);
}

static void update_flip_digits(const struct tm *lt, bool snap_all) {
    int d[6] = {
        (lt->tm_hour / 10) % 10, lt->tm_hour % 10,
        (lt->tm_min  / 10) % 10, lt->tm_min  % 10,
        (lt->tm_sec  / 10) % 10, lt->tm_sec  % 10,
    };
    for (int i = 0; i < 6; i++) {
        if (snap_all) {
            s_slots[i].old_d = d[i];
            s_slots[i].cur_d = d[i];
            s_slots[i].prog  = 1.0f;
        } else if (d[i] != s_slots[i].cur_d) {
            s_slots[i].old_d = s_slots[i].cur_d;
            s_slots[i].cur_d = d[i];
            s_slots[i].prog  = 0.0f;
        }
    }
}

static bool step_flip_anims(float dt) {
    bool active = false;
    int max_slot = (s_view == VIEW_FULL_CLK) ? 6 : 4;
    for (int i = 0; i < 6; i++) {
        if (s_slots[i].prog < 1.0f) {
            s_slots[i].prog += dt / FLIP_DUR_S;
            if (s_slots[i].prog >= 1.0f) {
                s_slots[i].prog = 1.0f;
                s_slots[i].old_d = s_slots[i].cur_d;
            } else if (i < max_slot) {
                active = true;
            }
        }
    }
    return active;
}

static void draw_top_strip(const char *left, bool wifi_active) {
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 10, false);
    if (left) byok_gfx_str_ui_max(4, 2, left, 176, false);

    // Compact right-aligned Battery + optional active Wi-Fi icon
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
    if (wifi_active) {
        x -= (4 + 9);
        byok_gfx_icon_wifi(x, 1, true);
    }
    byok_gfx_hline(0, 10, BYOK_LCD_W, true);
}

static void render_view_desk(const struct tm *lt, time_t now_utc, const weather_state_t *wx) {
    byok_gfx_clear(true);

    // Top strip: Date + Seconds + Sync status
    char hdr[48];
    if (lt->tm_year + 1900 >= 2024) {
        snprintf(hdr, sizeof(hdr), "%04d-%02d-%02d %s  :%02d",
                 lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday,
                 wday_str(lt->tm_wday), lt->tm_sec);
    } else {
        snprintf(hdr, sizeof(hdr), "SYNCING CLOCK...  :%02d", lt->tm_sec);
    }
    draw_top_strip(hdr, wx->wifi_online || wx->syncing);

    // Left: 4 Mechanical Flip Cards (HH : MM), 34x60 each, y = 15..75
    const int cw = 34, ch = 60, cy = 15;
    flip_draw_card(3,   cy, cw, ch, s_slots[0].old_d, s_slots[0].cur_d, s_slots[0].prog);
    flip_draw_card(39,  cy, cw, ch, s_slots[1].old_d, s_slots[1].cur_d, s_slots[1].prog);
    flip_draw_colon(76, cy + ch / 2, (lt->tm_sec & 1) == 0);
    flip_draw_card(82,  cy, cw, ch, s_slots[2].old_d, s_slots[2].cur_d, s_slots[2].prog);
    flip_draw_card(118, cy, cw, ch, s_slots[3].old_d, s_slots[3].cur_d, s_slots[3].prog);

    // Subtle dotted vertical divider between Clock and Weather Station
    for (int y = 14; y < 77; y += 2) byok_gfx_pixel(156, y, true);

    // Right panel (x = 160..238): Classic ESP32 Weather Station
    weather_icon_t ic = weather_code_to_icon(wx->valid ? wx->wmo : -1, wx->is_day);
    weather_draw_icon24(160, 14, ic);

    // Bold 7x12 temp right beside the 24x24 weather icon + tiny crisp degree dot
    int tx = 188;
    if (wx->valid) {
        char num[8];
        snprintf(num, sizeof(num), "%d", conv_temp(wx->temp_c, wx->use_fahrenheit));
        byok_gfx_str7x12(tx, 19, num, false);
        int nx = tx + (int)strlen(num) * 7 + 1;
        byok_gfx_rect(nx, 19, 3, 3, true); // crisp 3x3 degree symbol
        char unit[2] = {wx->use_fahrenheit ? 'F' : 'C', 0};
        byok_gfx_str_ui(nx + 4, 24, unit, false);
    } else {
        byok_gfx_str7x12(tx, 19, "--", false);
    }

    // Condition label, Min/Max + Humidity, City, Sync status
    const char *cond = weather_code_label(wx->valid ? wx->wmo : -1, wx->is_day);
    byok_gfx_str_ui_max(161, 41, cond, 238, false);

    char l_hl[40];
    if (wx->valid) {
        snprintf(l_hl, sizeof(l_hl), "%d~%d  H%d%%",
                 conv_temp(wx->days[0].t_min, wx->use_fahrenheit),
                 conv_temp(wx->days[0].t_max, wx->use_fahrenheit),
                 wx->humidity);
    } else {
        snprintf(l_hl, sizeof(l_hl), "%.31s", wx->status);
    }
    byok_gfx_str_ui_max(161, 51, l_hl, 238, false);
    byok_gfx_str_ui_max(161, 61, wx->valid ? wx->city : "EXEC:Sync", 238, false);

    char sync_s[20];
    format_sync_age(wx, now_utc, sync_s, sizeof(sync_s));
    byok_gfx_str_ui_max(161, 71, sync_s, 238, false);

    byok_lcd_flush();
}

static void render_view_full_clock(const struct tm *lt, const weather_state_t *wx) {
    byok_gfx_clear(true);

    char hdr[64];
    if (lt->tm_year + 1900 >= 2024 && wx->valid) {
        snprintf(hdr, sizeof(hdr), "%02d-%02d %s  %.14s %d%c",
                 lt->tm_mon + 1, lt->tm_mday, wday_str(lt->tm_wday),
                 wx->city, conv_temp(wx->temp_c, wx->use_fahrenheit),
                 wx->use_fahrenheit ? 'F' : 'C');
    } else if (lt->tm_year + 1900 >= 2024) {
        snprintf(hdr, sizeof(hdr), "%04d-%02d-%02d %s",
                 lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday, wday_str(lt->tm_wday));
    } else {
        snprintf(hdr, sizeof(hdr), "FLIP CLOCK  (%.20s)", wx->status);
    }
    draw_top_strip(hdr, wx->wifi_online || wx->syncing);

    // 6 Full-Screen Mechanical Flip Cards: HH : MM : SS (34x60 each, centered x=6..234)
    const int cw = 34, ch = 60, cy = 15;
    flip_draw_card(6,   cy, cw, ch, s_slots[0].old_d, s_slots[0].cur_d, s_slots[0].prog);
    flip_draw_card(42,  cy, cw, ch, s_slots[1].old_d, s_slots[1].cur_d, s_slots[1].prog);
    flip_draw_colon(79, cy + ch / 2, true);
    flip_draw_card(85,  cy, cw, ch, s_slots[2].old_d, s_slots[2].cur_d, s_slots[2].prog);
    flip_draw_card(121, cy, cw, ch, s_slots[3].old_d, s_slots[3].cur_d, s_slots[3].prog);
    flip_draw_colon(158, cy + ch / 2, true);
    flip_draw_card(164, cy, cw, ch, s_slots[4].old_d, s_slots[4].cur_d, s_slots[4].prog);
    flip_draw_card(200, cy, cw, ch, s_slots[5].old_d, s_slots[5].cur_d, s_slots[5].prog);

    byok_lcd_flush();
}

static void render_view_forecast(const struct tm *lt, time_t now_utc, const weather_state_t *wx) {
    byok_gfx_clear(true);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "%02d:%02d  %.18s", lt->tm_hour, lt->tm_min,
             wx->valid ? wx->city : "WEATHER");
    draw_top_strip(hdr, wx->wifi_online || wx->syncing);

    if (!wx->valid) {
        byok_gfx_str_ui(16, 28, "Waiting for Wi-Fi weather sync...", false);
        byok_gfx_str_ui(16, 42, "Press EXEC to sync now", false);
    } else {
        for (int col = 0; col < 3; col++) {
            int x0 = col * 80;
            if (col > 0) {
                for (int y = 13; y < 66; y += 2) byok_gfx_pixel(x0, y, true);
            }
            const char *day_lbl = date_to_wday_label(wx->days[col].date, col);
            int dw = byok_gfx_ui_width(day_lbl);
            byok_gfx_str_ui(x0 + (80 - dw) / 2, 13, day_lbl, false);

            weather_icon_t ic = weather_code_to_icon(wx->days[col].wmo, true);
            weather_draw_icon24(x0 + (80 - 24) / 2, 22, ic);

            const char *cl = weather_code_label(wx->days[col].wmo, true);
            int cw_px = byok_gfx_ui_width(cl);
            byok_gfx_str_ui_max(x0 + (cw_px < 76 ? (80 - cw_px) / 2 : 2), 48, cl, x0 + 78, false);

            char hl[20];
            snprintf(hl, sizeof(hl), "%d~%d%c",
                     conv_temp(wx->days[col].t_min, wx->use_fahrenheit),
                     conv_temp(wx->days[col].t_max, wx->use_fahrenheit),
                     wx->use_fahrenheit ? 'F' : 'C');
            int hw = byok_gfx_ui_width(hl);
            byok_gfx_str_ui(x0 + (80 - hw) / 2, 58, hl, false);
        }
    }

    // Bottom detail bar
    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    char foot[64];
    char sync_s[20];
    format_sync_age(wx, now_utc, sync_s, sizeof(sync_s));
    if (wx->valid) {
        snprintf(foot, sizeof(foot), "Feels %d%c  H:%d%%  W:%.0fkm/h  %s",
                 conv_temp(wx->feels_c, wx->use_fahrenheit),
                 wx->use_fahrenheit ? 'F' : 'C',
                 wx->humidity, wx->wind_kmh, sync_s);
    } else {
        snprintf(foot, sizeof(foot), "UP/DN:View  EXEC:Sync  PWR:TomatOS");
    }
    byok_gfx_str_ui_max(4, 71, foot, BYOK_LCD_W - 4, false);

    byok_lcd_flush();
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
    byok_led_set(BYOK_LED_OFF, 0, 0, 0); // Calm desk clock — LED off unless syncing/action
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();
    byok_sd_mount();

    // Seed system clock instantly from onboard PCF8563 hardware RTC (if valid)
    time_t rtc_utc = 0;
    if (rtc_pcf8563_read_utc(&rtc_utc)) {
        struct timeval tv = {.tv_sec = rtc_utc, .tv_usec = 0};
        settimeofday(&tv, NULL);
    }

    load_saved_view();
    ESP_LOGI(TAG, "Flip Weather started (view=%d)", (int)s_view);
    weather_net_start();

    weather_state_t wx;
    weather_net_get_state(&wx);
    struct tm lt;
    time_t now_utc = 0;
    get_local_tm(wx.tz_offset_sec, &lt, &now_utc);
    update_flip_digits(&lt, true);

    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;

    int last_sec = -1;
    bool last_syncing = false;
    bool last_valid = false;
    int64_t last_frame_us = esp_timer_get_time();
    bool anim_active = false;

    for (;;) {
        bool dirty = false;

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER ||
                (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS)) {
                weather_net_stop();
                byok_return_to_launcher();
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                weather_net_stop();
                byok_power_off();
            } else if (bev.id == BYOK_BTN_UP && bev.kind == BYOK_BTN_EVT_PRESS) {
                s_view = (wx_view_t)((s_view + VIEW_COUNT - 1) % VIEW_COUNT);
                save_view(s_view);
                dirty = true;
            } else if (bev.id == BYOK_BTN_DOWN && bev.kind == BYOK_BTN_EVT_PRESS) {
                s_view = (wx_view_t)((s_view + 1) % VIEW_COUNT);
                save_view(s_view);
                dirty = true;
            } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                byok_led_flash(0, 24, 36, 350);
                weather_net_trigger_sync();
                dirty = true;
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                byok_backlight_cycle();
                byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            }
        }

        weather_net_get_state(&wx);
        get_local_tm(wx.tz_offset_sec, &lt, &now_utc);

        int64_t now_us = esp_timer_get_time();
        int64_t now_ms = now_us / 1000LL;
        if ((now_ms - s_last_batt_ms) >= 15000) {
            s_last_batt_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }

        if (wx.syncing != last_syncing || wx.valid != last_valid) {
            last_syncing = wx.syncing;
            last_valid = wx.valid;
            if (wx.syncing) byok_led_set(BYOK_LED_BREATHE, 0, 12, 28);
            else byok_led_set(BYOK_LED_OFF, 0, 0, 0);
            dirty = true;
        }

        if (lt.tm_sec != last_sec) {
            last_sec = lt.tm_sec;
            update_flip_digits(&lt, false);
            dirty = true;
        }

        if (dirty || anim_active) {
            float dt = (float)(now_us - last_frame_us) / 1000000.0f;
            if (dt > 0.05f || dt < 0.005f) dt = 0.028f;
            last_frame_us = now_us;
            anim_active = step_flip_anims(dt);

            if (s_view == VIEW_DESK) render_view_desk(&lt, now_utc, &wx);
            else if (s_view == VIEW_FULL_CLK) render_view_full_clock(&lt, &wx);
            else render_view_forecast(&lt, now_utc, &wx);
        } else {
            last_frame_us = now_us;
        }

        if (anim_active) {
            int64_t spent = (esp_timer_get_time() - now_us) / 1000LL;
            int wait_ms = 28 - (int)spent; // ~35 FPS mechanical flip animation
            if (wait_ms < 2) wait_ms = 2;
            vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}
