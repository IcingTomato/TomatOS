// TomatOS Paper Stock & Crypto Terminal (06_Stock_Ticker.bin)
// Built for PaperMono-Lite 480x800 E-Ink:
//  - View 0 (WATCHLIST): All 15 indices/stocks/commodities visible at once with inline mini sparklines & % pills!
//                        Tap any row to open its full K-Line Chart!
//  - View 1 (K-LINE):    Detailed 480x800 OHLC Candlestick Chart + MA5 trendline + OHLC/Vol summary card
//  - Bottom touch dock:  VIEW | RANGE (1D/5D/1M/6M) | REFRESH | TOMATOS

#include "byok_bsp.h"
#include "stock_net.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#define NVS_NS "m5p_stk"

typedef enum {
    VIEW_BOARD = 0,
    VIEW_KLINE = 1,
} stk_view_t;

static stock_state_t       s_st;
static stk_view_t          s_view   = VIEW_BOARD;
static stock_range_t       s_range  = STK_RANGE_1D;
static int                 s_sel    = 0;
static int                 s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;

static void prefs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0, r = 0, sel = 0;
    if (nvs_get_u8(h, "view", &v) == ESP_OK && v <= 1) s_view = (stk_view_t)v;
    if (nvs_get_u8(h, "range", &r) == ESP_OK && r < STK_RANGE_COUNT) s_range = (stock_range_t)r;
    if (nvs_get_u8(h, "sel", &sel) == ESP_OK && sel < STOCK_MAX_ITEMS) s_sel = sel;
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "view", (uint8_t)s_view);
    nvs_set_u8(h, "range", (uint8_t)s_range);
    nvs_set_u8(h, "sel", (uint8_t)s_sel);
    nvs_commit(h);
    nvs_close(h);
}

static void fmt_price(double v, char *buf, size_t sz) {
    double av = fabs(v);
    if (av >= 10000.0) snprintf(buf, sz, "%.1f", v);
    else if (av >= 1.0 || av == 0.0) snprintf(buf, sz, "%.2f", v);
    else snprintf(buf, sz, "%.4f", v);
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

static void draw_sparkline(int x0, int y0, int w, int h, const stock_quote_t *q) {
    if (!q->valid || q->candle_count < 2) return;
    float lo = q->candles[0].close, hi = lo;
    for (int i = 1; i < q->candle_count; i++) {
        if (q->candles[i].close < lo) lo = q->candles[i].close;
        if (q->candles[i].close > hi) hi = q->candles[i].close;
    }
    if (hi - lo < 1e-5f) { lo -= 1.0f; hi += 1.0f; }
    int prev_x = x0, prev_y = y0 + h / 2;
    for (int i = 0; i < q->candle_count; i++) {
        int px = x0 + (i * (w - 1)) / (q->candle_count - 1);
        int py = y0 + h - 1 - (int)(((q->candles[i].close - lo) / (hi - lo)) * (float)(h - 2));
        if (i > 0) {
            byok_gfx_line(prev_x, prev_y, px, py, true);
            byok_gfx_line(prev_x, prev_y + 1, px, py + 1, true);
        }
        prev_x = px; prev_y = py;
    }
}

static void render_board(void) {
    int sw = BYOK_LCD_W;
    byok_gfx_clear(true);

    char hdr[56];
    snprintf(hdr, sizeof(hdr), "MARKETS [%s] %s", stock_range_name(s_range), s_st.status);
    byok_gfx_str_ui_s_max(16, 14, hdr, sw - 176, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, s_st.wifi_online, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_hline(16, 42, sw - 32, true);

    int n = s_st.count;
    if (n > 15) n = 15;
    int rh = 45;
    int y0 = 50;

    for (int i = 0; i < n; i++) {
        const stock_quote_t *q = &s_st.items[i];
        int y = y0 + i * rh;
        bool sel = (i == s_sel);
        if (sel) byok_gfx_fill_rect(8, y + 6, 5, rh - 12, true);

        byok_gfx_str_ui_s_max(20, y + 14, q->label[0] ? q->label : q->symbol, 150, 2, false);
        draw_sparkline(162, y + 10, 74, 24, q);

        char pbuf[20] = "--", chg_s[16] = "--";
        if (q->valid) {
            fmt_price(q->price, pbuf, sizeof(pbuf));
            snprintf(chg_s, sizeof(chg_s), "%+.2f%%", q->change_pct);
        }
        int pw = byok_gfx_ui_width_s(pbuf, 2);
        byok_gfx_str_ui_s(354 - pw, y + 14, pbuf, 2, false);

        bool up = (q->valid && q->change_pct >= 0.0);
        if (up) {
            byok_gfx_fill_round_rect(368, y + 9, 98, 26, 4, true);
            int cw = byok_gfx_ui_width_s(chg_s, 2);
            byok_gfx_str_ui_s(368 + (98 - cw) / 2, y + 16, chg_s, 2, true);
        } else {
            byok_gfx_round_rect(368, y + 9, 98, 26, 4, true);
            int cw = byok_gfx_ui_width_s(chg_s, 2);
            byok_gfx_str_ui_s(368 + (98 - cw) / 2, y + 16, chg_s, 2, false);
        }

        for (int px = 18; px < sw - 18; px += 4) byok_gfx_pixel(px, y + rh - 1, true);
    }

    draw_bottom_dock("K-LINE", stock_range_name(s_range), "REFRESH", "TOMATOS");
    byok_lcd_flush();
}

static void render_kline(void) {
    int sw = BYOK_LCD_W;
    byok_gfx_clear(true);
    if (s_sel >= s_st.count) s_sel = 0;
    const stock_quote_t *q = &s_st.items[s_sel];

    char hdr[56];
    snprintf(hdr, sizeof(hdr), "%s (%s)  [%s]", q->label, q->symbol, stock_range_name(s_range));
    byok_gfx_str_ui_s_max(16, 14, hdr, sw - 176, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, s_st.wifi_online, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_hline(16, 42, sw - 32, true);

    // Big Quote Header Card (y = 54..192)
    byok_gfx_round_rect(20, 54, sw - 40, 138, 8, true);
    if (q->valid) {
        char pbuf[24], cbuf[40], hl[64];
        fmt_price(q->price, pbuf, sizeof(pbuf));
        byok_gfx_str7x12_s(36, 72, pbuf, 4, false);
        snprintf(cbuf, sizeof(cbuf), "%+.2f (%+.2f%%) %s", q->change, q->change_pct, q->currency);
        byok_gfx_str_ui_s_max(36, 134, cbuf, sw - 36, 2, false);
        snprintf(hl, sizeof(hl), "H %.2f   L %.2f   PREV %.2f", q->day_high, q->day_low, q->prev_close);
        byok_gfx_str_ui_s_max(36, 162, hl, sw - 36, 2, false);
    } else {
        byok_gfx_str7x12_s(36, 104, "Fetching quote...", 2, false);
    }

    // Large OHLC Candlestick Chart (y = 212..680)
    int cx0 = 24, cy0 = 212, cw = sw - 48, ch = 468;
    byok_gfx_rect(cx0, cy0, cw, ch, true);

    if (q->valid && q->candle_count >= 2) {
        float lo = q->candles[0].low, hi = q->candles[0].high;
        for (int i = 1; i < q->candle_count; i++) {
            if (q->candles[i].low < lo) lo = q->candles[i].low;
            if (q->candles[i].high > hi) hi = q->candles[i].high;
        }
        if (hi - lo < 1e-5f) { lo -= 1.0f; hi += 1.0f; }

        // Horizontal reference grid lines + price labels
        for (int g = 1; g <= 3; g++) {
            int gy = cy0 + (ch * g) / 4;
            for (int px = cx0 + 2; px < cx0 + cw - 2; px += 6) byok_gfx_pixel(px, gy, true);
            char gl[20];
            fmt_price(hi - (hi - lo) * ((float)g / 4.0f), gl, sizeof(gl));
            byok_gfx_str_ui_s(cx0 + 6, gy - 14, gl, 2, false);
        }

        int n = q->candle_count;
        int slot_w = (cw - 16) / n;
        if (slot_w < 4) slot_w = 4;
        int body_w = (slot_w * 6) / 10;
        if (body_w < 3) body_w = 3;

        int prev_mx = -1, prev_my = -1;
        for (int i = 0; i < n; i++) {
            const stock_candle_t *c = &q->candles[i];
            int xc = cx0 + 8 + i * slot_w + slot_w / 2;
            int yh = cy0 + 10 + (int)(((hi - c->high) / (hi - lo)) * (float)(ch - 20));
            int yl = cy0 + 10 + (int)(((hi - c->low)  / (hi - lo)) * (float)(ch - 20));
            int yo = cy0 + 10 + (int)(((hi - c->open) / (hi - lo)) * (float)(ch - 20));
            int yc = cy0 + 10 + (int)(((hi - c->close) / (hi - lo)) * (float)(ch - 20));

            // Wick
            byok_gfx_vline(xc, yh, (yl - yh > 1) ? (yl - yh) : 1, true);
            int top = (yo < yc) ? yo : yc;
            int bh = abs(yc - yo);
            if (bh < 2) bh = 2;
            if (c->close >= c->open) {
                // Hollow bullish candle
                byok_gfx_fill_rect(xc - body_w / 2, top, body_w, bh, false);
                byok_gfx_rect(xc - body_w / 2, top, body_w, bh, true);
            } else {
                // Solid bearish candle
                byok_gfx_fill_rect(xc - body_w / 2, top, body_w, bh, true);
            }

            // MA5 moving average trendline
            int ma_cnt = 0;
            float ma_sum = 0.0f;
            for (int k = i; k >= 0 && k > i - 5; k--) { ma_sum += q->candles[k].close; ma_cnt++; }
            int ym = cy0 + 10 + (int)(((hi - (ma_sum / (float)ma_cnt)) / (hi - lo)) * (float)(ch - 20));
            if (prev_mx >= 0) byok_gfx_line(prev_mx, prev_my, xc, ym, true);
            prev_mx = xc; prev_my = ym;
        }
    }

    char hint[80];
    snprintf(hint, sizeof(hint), "SWIPE L/R: SWITCH (%d/%d)   HOLLOW=UP  SOLID=DOWN", s_sel + 1, s_st.count);
    byok_gfx_str_ui_s_max(20, 698, hint, sw - 20, 2, false);

    draw_bottom_dock("LIST", stock_range_name(s_range), "REFRESH", "TOMATOS");
    byok_lcd_flush();
}

static void render_current(void) {
    if (s_view == VIEW_BOARD) render_board();
    else                      render_kline();
}

static void stop_and_exit(void) {
    stock_net_stop();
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

    int bl = 20; uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    prefs_load();
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(byok_settings_load_dark_mode());
    byok_buttons_init();
    m5p_touch_init();
    byok_sd_mount();

    stock_net_start(s_range);
    stock_net_set_priority(s_sel);
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();

    stock_net_get_state(&s_st);
    render_current();

    uint32_t last_seq = s_st.seq;
    int64_t last_seq_draw = esp_timer_get_time() / 1000LL;

    for (;;) {
        bool dirty = false;
        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
            if (tev.kind == M5P_TOUCH_SWIPE_LEFT && s_st.count > 0) {
                s_sel = (s_sel + 1) % s_st.count;
                stock_net_set_priority(s_sel);
                prefs_save();
                dirty = true;
            } else if (tev.kind == M5P_TOUCH_SWIPE_RIGHT && s_st.count > 0) {
                s_sel = (s_sel + s_st.count - 1) % s_st.count;
                stock_net_set_priority(s_sel);
                prefs_save();
                dirty = true;
            } else if (tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 58) {
                int slot = (tev.x * 4) / sw;
                if (slot == 0) { s_view = (s_view == VIEW_BOARD) ? VIEW_KLINE : VIEW_BOARD; prefs_save(); dirty = true; }
                else if (slot == 1) {
                    s_range = (stock_range_t)((s_range + 1) % STK_RANGE_COUNT);
                    stock_net_set_range(s_range);
                    prefs_save();
                    dirty = true;
                } else if (slot == 2) {
                    stock_net_trigger_refresh();
                    byok_gfx_toast("MARKETS", "Refreshing quotes...", "");
                    dirty = true;
                } else { stop_and_exit(); }
            } else if (tev.kind == M5P_TOUCH_TAP && s_view == VIEW_BOARD && tev.y >= 50 && tev.y < 50 + 15 * 45) {
                int idx = (tev.y - 50) / 45;
                if (idx >= 0 && idx < s_st.count) {
                    s_sel = idx;
                    s_view = VIEW_KLINE;
                    stock_net_set_priority(s_sel);
                    prefs_save();
                    dirty = true;
                }
            }
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER || bev.id == BYOK_BTN_POWER) stop_and_exit();
            else if (bev.id == BYOK_BTN_UP && s_st.count > 0) { s_sel = (s_sel + s_st.count - 1) % s_st.count; stock_net_set_priority(s_sel); dirty = true; }
            else if (bev.id == BYOK_BTN_DOWN && s_st.count > 0) { s_sel = (s_sel + 1) % s_st.count; stock_net_set_priority(s_sel); dirty = true; }
            else if (bev.id == BYOK_BTN_EXECUTE) { s_view = (s_view == VIEW_BOARD) ? VIEW_KLINE : VIEW_BOARD; dirty = true; }
        }

        stock_net_get_state(&s_st);
        int64_t now_ms = esp_timer_get_time() / 1000LL;
        // Batch E-Ink updates when new quotes stream in (~4s minimum gap so E-Ink doesn't thrash)
        if (!dirty && s_st.seq != last_seq && (now_ms - last_seq_draw) >= 4000) {
            last_seq = s_st.seq;
            last_seq_draw = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }

        if (dirty) {
            render_current();
            last_seq = s_st.seq;
            last_seq_draw = esp_timer_get_time() / 1000LL;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
