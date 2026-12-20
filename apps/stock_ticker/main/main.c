// TomatOS Stock & Crypto Ticker Terminal (06_Stock_Ticker.bin)
// Pocket Bloomberg / TickrMeter tailored for BYOK's 240x80 amber monochrome LCD:
//  - View 0 (DESK):   Split-screen bold price card + gain/loss pill + live sparkline chart w/ dither fill
//  - View 1 (K-LINE): Full-screen 240x70 OHLC Candlestick chart + MA5 trendline
//  - View 2 (BOARD):  Scrollable Watchlist with inline 42px mini sparklines & % pills
//  - View 3 (TAPE):   2x2 Live Quad Matrix + smooth 25 FPS inverted Wall Street scrolling ticker tape
//
// Live data: Yahoo Finance v8 Chart API (US/HK/A-Share/Indices/Gold/Crypto) + Tencent qt.gtimg.cn fallback.
// Custom watchlist configurable via /sdcard/config/stocks.json.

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

static const char *TAG = "stock_ticker";

#define NVS_NS "byok_stk"

typedef enum {
    VIEW_DESK  = 0,
    VIEW_KLINE = 1,
    VIEW_BOARD = 2,
    VIEW_TAPE  = 3,
    VIEW_COUNT = 4,
} stk_view_t;

static const char *VIEW_NAMES[VIEW_COUNT] = {"Ticker Desk", "K-Line Chart", "Watchlist", "Quad + Tape"};
static const int   CYCLE_STEPS[3]         = {0, 10, 30};

static stock_state_t       s_st;
static stk_view_t          s_view         = VIEW_DESK;
static stock_range_t       s_range        = STK_RANGE_1D;
static int                 s_sel          = 0;
static int                 s_board_scroll = 0;
static int                 s_quad_page    = 0;
static int                 s_auto_cycle   = 0;   // 0=OFF, 10, 30 sec
static bool                s_menu_open    = false;
static int                 s_menu_sel     = 0;

static int                 s_tape_x       = 0;
static int64_t             s_last_cycle_ms = 0;
static int                 s_batt_pct     = -1;
static byok_charge_state_t s_chg          = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

static void prefs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0, r = 0, cyc = 0, sel = 0;
    if (nvs_get_u8(h, "view", &v) == ESP_OK && v < VIEW_COUNT) s_view = (stk_view_t)v;
    if (nvs_get_u8(h, "range", &r) == ESP_OK && r < STK_RANGE_COUNT) s_range = (stock_range_t)r;
    if (nvs_get_u8(h, "cycle", &cyc) == ESP_OK) s_auto_cycle = cyc;
    if (nvs_get_u8(h, "sel", &sel) == ESP_OK && sel < STOCK_MAX_ITEMS) s_sel = sel;
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "view", (uint8_t)s_view);
    nvs_set_u8(h, "range", (uint8_t)s_range);
    nvs_set_u8(h, "cycle", (uint8_t)s_auto_cycle);
    nvs_set_u8(h, "sel", (uint8_t)s_sel);
    nvs_commit(h);
    nvs_close(h);
}

// ---------- Formatting & Low-Level Graphics Helpers ----------

static void fmt_price(double v, char *buf, size_t sz) {
    double av = fabs(v);
    if (av >= 10000.0) snprintf(buf, sz, "%.1f", v);
    else if (av >= 1.0 || av == 0.0) snprintf(buf, sz, "%.2f", v);
    else snprintf(buf, sz, "%.4f", v);
}

static void fmt_compact_vol(double v, char *buf, size_t sz) {
    if (v >= 1e9) snprintf(buf, sz, "%.1fB", v / 1e9);
    else if (v >= 1e6) snprintf(buf, sz, "%.1fM", v / 1e6);
    else if (v >= 1e3) snprintf(buf, sz, "%.1fK", v / 1e3);
    else snprintf(buf, sz, "%.0f", v);
}

static void draw_line_clip(int x0, int y0, int x1, int y1,
                           int cx0, int cy0, int cx1, int cy1, bool ink) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        if (x0 >= cx0 && x0 <= cx1 && y0 >= cy0 && y0 <= cy1) {
            byok_gfx_pixel(x0, y0, ink);
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

// Crisp geometric 9x14 bold financial digit renderer (2px thick stems, ultra-legible!)
// Segments: A=top, B=top-right, C=bot-right, D=bot, E=bot-left, F=top-left, G=mid
static int draw_big_char(int x, int y, char c) {
    static const uint8_t SEG[10] = {
        0x3F, // 0: A B C D E F
        0x06, // 1: B C
        0x5B, // 2: A B D E G
        0x4F, // 3: A B C D G
        0x66, // 4: B C F G
        0x6D, // 5: A C D F G
        0x7D, // 6: A C D E F G
        0x07, // 7: A B C
        0x7F, // 8: all
        0x6F, // 9: A B C D F G
    };
    if (c == '.') {
        byok_gfx_fill_rect(x + 1, y + 11, 2, 3, true);
        return 4;
    }
    if (c == '-') {
        byok_gfx_fill_rect(x + 1, y + 6, 6, 2, true);
        return 8;
    }
    if (c == ' ') return 5;
    if (c < '0' || c > '9') return 6;

    uint8_t m = SEG[c - '0'];
    const int w = 9, h = 14, mid = 6;
    if (m & 0x01) byok_gfx_fill_rect(x + 1, y,         w - 2, 2, true); // A
    if (m & 0x02) byok_gfx_fill_rect(x + w - 2, y + 1, 2, mid,   true); // B
    if (m & 0x04) byok_gfx_fill_rect(x + w - 2, y + mid + 1, 2, h - mid - 2, true); // C
    if (m & 0x08) byok_gfx_fill_rect(x + 1, y + h - 2, w - 2, 2, true); // D
    if (m & 0x10) byok_gfx_fill_rect(x,     y + mid + 1, 2, h - mid - 2, true); // E
    if (m & 0x20) byok_gfx_fill_rect(x,     y + 1,     2, mid,   true); // F
    if (m & 0x40) byok_gfx_fill_rect(x + 1, y + mid,   w - 2, 2, true); // G
    return 11;
}

static int measure_big_str(const char *s) {
    int w = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '.') w += 4;
        else if (*p == '-') w += 8;
        else if (*p == ' ') w += 5;
        else if (*p >= '0' && *p <= '9') w += 11;
        else w += 6;
    }
    return w > 0 ? w - 2 : 0;
}

static void draw_big_str(int x, int y, const char *s) {
    int cx = x;
    for (const char *p = s; *p; p++) {
        cx += draw_big_char(cx, y, *p);
    }
}

static void draw_tri_up(int x, int y, bool ink) {
    byok_gfx_pixel(x + 2, y, ink);
    byok_gfx_hline(x + 1, y + 1, 3, ink);
    byok_gfx_hline(x,     y + 2, 5, ink);
    byok_gfx_hline(x,     y + 3, 5, ink);
}

static void draw_tri_dn(int x, int y, bool ink) {
    byok_gfx_hline(x,     y,     5, ink);
    byok_gfx_hline(x,     y + 1, 5, ink);
    byok_gfx_hline(x + 1, y + 2, 3, ink);
    byok_gfx_pixel(x + 2, y + 3, ink);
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

// Reusable sparkline chart (used in Desk panel, Watchlist inline rows, and 2x2 Quad cells!)
static void draw_sparkline(const stock_quote_t *q, int x0, int y0, int w, int h,
                           bool dither_fill, bool show_prev_line, bool end_dot) {
    if (!q || !q->valid || q->candle_count < 2 || w < 8 || h < 5) {
        // Subtle dotted placeholder baseline
        int ym = y0 + h / 2;
        for (int x = x0; x < x0 + w; x += 3) byok_gfx_pixel(x, ym, true);
        return;
    }

    int n = q->candle_count;
    float lo = q->candles[0].close, hi = q->candles[0].close;
    for (int i = 1; i < n; i++) {
        float v = q->candles[i].close;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (show_prev_line && q->prev_close > 0.0 && s_range == STK_RANGE_1D) {
        float pc = (float)q->prev_close;
        if (pc < lo) lo = pc;
        if (pc > hi) hi = pc;
    }
    float span = hi - lo;
    if (span < 1e-5f) {
        lo -= 1.0f;
        hi += 1.0f;
        span = 2.0f;
    }

    int x1 = x0 + w - 1;
    int y1 = y0 + h - 1;

    // Optional dotted previous-close reference line
    if (show_prev_line && q->prev_close > 0.0 && s_range == STK_RANGE_1D) {
        int py = y1 - (int)lroundf((((float)q->prev_close - lo) / span) * (float)(h - 1));
        if (py >= y0 && py <= y1) {
            for (int x = x0; x <= x1; x += 4) byok_gfx_pixel(x, py, true);
        }
    }

    int prev_px = x0, prev_py = y1;
    for (int i = 0; i < n; i++) {
        int px = x0 + (i * (w - 1)) / (n - 1);
        int py = y1 - (int)lroundf(((q->candles[i].close - lo) / span) * (float)(h - 1));
        if (py < y0) py = y0;
        if (py > y1) py = y1;

        if (i > 0) {
            // Optional delicate checkerboard dither area fill under segment
            if (dither_fill && px > prev_px) {
                for (int cx = prev_px; cx <= px; cx++) {
                    float t = (float)(cx - prev_px) / (float)(px - prev_px);
                    int sy = prev_py + (int)lroundf(t * (float)(py - prev_py));
                    for (int cy = sy + 2; cy <= y1; cy++) {
                        if (((cx + cy) & 1) == 0 && ((cx & 1) == 0)) {
                            byok_gfx_pixel(cx, cy, true);
                        }
                    }
                }
            }
            draw_line_clip(prev_px, prev_py, px, py, x0, y0, x1, y1, true);
        }
        prev_px = px;
        prev_py = py;
    }

    if (end_dot) {
        byok_gfx_fill_rect(prev_px - 1, prev_py - 1, 3, 3, true);
    }
}

// ---------- View 0: Ticker Desk (Hero TickrMeter Split-Screen) ----------

static void render_desk(void) {
    byok_gfx_clear(true);

    const stock_quote_t *q = (s_st.count > 0 && s_sel < s_st.count) ? &s_st.items[s_sel] : NULL;
    char hdr[64];
    if (q) {
        if (s_auto_cycle > 0) {
            snprintf(hdr, sizeof(hdr), "%d/%d  %s  %s  [%s] AUTO",
                     s_sel + 1, s_st.count, q->label,
                     q->currency[0] ? q->currency : "", stock_range_name(s_range));
        } else {
            snprintf(hdr, sizeof(hdr), "%d/%d  %s  %s  [%s]",
                     s_sel + 1, s_st.count, q->label,
                     q->currency[0] ? q->currency : "", stock_range_name(s_range));
        }
    } else {
        snprintf(hdr, sizeof(hdr), "STOCK TICKER  %s", s_st.status);
    }
    draw_top_strip(hdr, s_st.wifi_online);

    if (!q) {
        byok_gfx_str_ui(16, 36, "No symbols configured", false);
        return;
    }

    // Left Quote Card (x = 0..121)
    byok_gfx_str_ui_max(4, 13, q->short_name[0] ? q->short_name : q->symbol, 118, false);

    if (q->valid) {
        char pstr[24];
        fmt_price(q->price, pstr, sizeof(pstr));
        if (measure_big_str(pstr) <= 114) {
            draw_big_str(4, 24, pstr);
        } else {
            byok_gfx_str7x12(4, 26, pstr, false);
        }

        // Gain / Loss Pill Badge (solid inverted for gain, crisp hollow outline for loss!)
        bool up = (q->change >= -1e-6);
        char cbuf[32];
        char dstr[16];
        fmt_price(fabs(q->change), dstr, sizeof(dstr));
        snprintf(cbuf, sizeof(cbuf), "%c%s  %+.2f%%", up ? '+' : '-', dstr, q->change_pct);
        int cw = byok_gfx_ui_width(cbuf);
        int pw = cw + 14;
        if (pw > 114) pw = 114;

        if (up) {
            byok_gfx_fill_round_rect(4, 42, pw, 11, 2, true);
            draw_tri_up(7, 45, false);
            byok_gfx_str_ui_max(15, 45, cbuf, 4 + pw - 2, true);
        } else {
            byok_gfx_round_rect(4, 42, pw, 11, 2, true);
            draw_tri_dn(7, 46, true);
            byok_gfx_str_ui_max(15, 45, cbuf, 4 + pw - 2, false);
        }

        // Day High / Low & Volume footer
        byok_gfx_hline(4, 57, 114, true);
        char hs[16], ls[16], hl[40];
        fmt_price(q->day_high, hs, sizeof(hs));
        fmt_price(q->day_low, ls, sizeof(ls));
        snprintf(hl, sizeof(hl), "H:%s L:%s", hs, ls);
        byok_gfx_str4x6_n(4, 61, hl, 28, false);

        char foot[64];
        if (q->volume > 100.0) {
            char vs[16];
            fmt_compact_vol(q->volume, vs, sizeof(vs));
            snprintf(foot, sizeof(foot), "Vol:%s  %s", vs, q->from_fallback ? "QT" : s_st.status);
        } else {
            char ps[16];
            fmt_price(q->prev_close, ps, sizeof(ps));
            snprintf(foot, sizeof(foot), "Prev:%s %s", ps, s_st.status);
        }
        byok_gfx_str4x6_n(4, 70, foot, 28, false);
    } else {
        byok_gfx_str7x12(6, 26, "---.--", false);
        byok_gfx_str_ui_max(6, 46, s_st.status, 118, false);
        byok_gfx_str4x6(6, 63, "UP/DN:Sym  EXEC:Menu", false);
    }

    // Right Sparkline Panel (x = 122..239)
    byok_gfx_vline(122, 11, 69, true);

    if (q->valid && q->candle_count >= 2) {
        float lo = q->candles[0].close, hi = q->candles[0].close;
        for (int i = 1; i < q->candle_count; i++) {
            float v = q->candles[i].close;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        char his[16], los[16];
        fmt_price(hi, his, sizeof(his));
        fmt_price(lo, los, sizeof(los));

        byok_gfx_str4x6(126, 13, stock_range_name(s_range), false);
        int hiw = (int)strlen(his) * 4;
        byok_gfx_str4x6(237 - hiw, 13, his, false);

        draw_sparkline(q, 126, 21, 111, 47, true, true, true);

        byok_gfx_str4x6(126, 71, q->symbol, false);
        int low = (int)strlen(los) * 4;
        byok_gfx_str4x6(237 - low, 71, los, false);
    } else {
        byok_gfx_str4x6(136, 40, q->valid ? "NO CHART DATA" : "LOADING CHART...", false);
    }
}

// ---------- View 1: Full-Screen OHLC Candlestick K-Line ----------

static void render_kline(void) {
    byok_gfx_clear(true);

    const stock_quote_t *q = (s_st.count > 0 && s_sel < s_st.count) ? &s_st.items[s_sel] : NULL;
    char hdr[64];
    if (q && q->valid) {
        char ps[16];
        fmt_price(q->price, ps, sizeof(ps));
        snprintf(hdr, sizeof(hdr), "%s %s %+.2f%% [%s K]",
                 q->label, ps, q->change_pct, stock_range_name(s_range));
    } else {
        snprintf(hdr, sizeof(hdr), "K-LINE  %s  %s", q ? q->label : "---", s_st.status);
    }
    draw_top_strip(hdr, s_st.wifi_online);

    if (!q || !q->valid || q->candle_count < 2) {
        byok_gfx_str_ui(16, 36, s_st.fetching ? "Fetching OHLC candles..." : "No OHLC chart data", false);
        return;
    }

    const int gx0 = 36, gx1 = 236, gy0 = 14, gy1 = 76;
    byok_gfx_vline(gx0 - 1, gy0, gy1 - gy0 + 1, true);
    byok_gfx_hline(gx0 - 1, gy1, gx1 - gx0 + 2, true);

    int n = q->candle_count;
    float lo = q->candles[0].low, hi = q->candles[0].high;
    for (int i = 1; i < n; i++) {
        if (q->candles[i].low < lo) lo = q->candles[i].low;
        if (q->candles[i].high > hi) hi = q->candles[i].high;
    }
    float span = hi - lo;
    if (span < 1e-5f) {
        lo -= 1.0f;
        hi += 1.0f;
        span = 2.0f;
    }

    // Left price axis (Hi / Mid / Lo) + subtle dotted horizontal lines
    float ticks[3] = {hi, (hi + lo) * 0.5f, lo};
    int tick_y[3] = {gy0, (gy0 + gy1) / 2, gy1 - 1};
    for (int t = 0; t < 3; t++) {
        char tb[16];
        fmt_price(ticks[t], tb, sizeof(tb));
        byok_gfx_str4x6_n(2, tick_y[t] - 2, tb, 8, false);
        if (t == 1) {
            for (int x = gx0 + 2; x <= gx1; x += 5) byok_gfx_pixel(x, tick_y[t], true);
        }
    }

    // Draw OHLC candlesticks
    int gw = gx1 - gx0;
    int slot = gw / n;
    if (slot < 3) slot = 3;
    int bw = (slot >= 7) ? 5 : (slot >= 4) ? 3 : 1;
    int x_off = gx0 + (gw - n * slot) / 2;

    int prev_mx = -1, prev_my = -1;
    for (int i = 0; i < n; i++) {
        const stock_candle_t *c = &q->candles[i];
        int cx = x_off + i * slot + slot / 2;
        int yh = gy1 - 1 - (int)lroundf(((c->high - lo) / span) * (float)(gy1 - gy0 - 2));
        int yl = gy1 - 1 - (int)lroundf(((c->low  - lo) / span) * (float)(gy1 - gy0 - 2));
        int yo = gy1 - 1 - (int)lroundf(((c->open - lo) / span) * (float)(gy1 - gy0 - 2));
        int yc = gy1 - 1 - (int)lroundf(((c->close - lo) / span) * (float)(gy1 - gy0 - 2));

        // Vertical wick
        if (yl >= yh) byok_gfx_vline(cx, yh, yl - yh + 1, true);

        int top = (yo < yc) ? yo : yc;
        int bot = (yo > yc) ? yo : yc;
        int bh = bot - top + 1;
        bool bull = (c->close >= c->open);

        if (bw == 1) {
            byok_gfx_vline(cx, top, bh, true);
        } else if (bh <= 1) {
            byok_gfx_hline(cx - bw / 2, top, bw, true);
        } else if (bull) {
            // Hollow crisp bullish candle (clear inside, 1px outline)
            byok_gfx_fill_rect(cx - bw / 2, top, bw, bh, false);
            byok_gfx_rect(cx - bw / 2, top, bw, bh, true);
        } else {
            // Solid black bearish candle
            byok_gfx_fill_rect(cx - bw / 2, top, bw, bh, true);
        }

        // Subtle MA5 moving average dotted overlay
        if (i >= 4) {
            float ma = 0.0f;
            for (int k = i - 4; k <= i; k++) ma += q->candles[k].close;
            ma *= 0.2f;
            int my = gy1 - 1 - (int)lroundf(((ma - lo) / span) * (float)(gy1 - gy0 - 2));
            if (prev_mx >= 0) {
                // Sparse dots along MA5 so candles stay crystal clear
                byok_gfx_pixel((prev_mx + cx) / 2, (prev_my + my) / 2, true);
            }
            prev_mx = cx;
            prev_my = my;
        }
    }
}

// ---------- View 2: Watchlist Board with Inline Mini Sparklines ----------

static void render_board(void) {
    byok_gfx_clear(true);

    char hdr[72];
    snprintf(hdr, sizeof(hdr), "WATCHLIST (%d)  [%s]  %s",
             s_st.count, stock_range_name(s_range), s_st.status);
    draw_top_strip(hdr, s_st.wifi_online);

    const int vis = 5;
    if (s_sel < s_board_scroll) s_board_scroll = s_sel;
    if (s_sel >= s_board_scroll + vis) s_board_scroll = s_sel - vis + 1;

    for (int row = 0; row < vis; row++) {
        int idx = s_board_scroll + row;
        if (idx >= s_st.count) break;
        const stock_quote_t *q = &s_st.items[idx];
        int y = 14 + row * 11;
        bool sel = (idx == s_sel);

        // Symbol pill on left
        if (sel) {
            byok_gfx_fill_round_rect(3, y - 2, 54, 10, 2, true);
            byok_gfx_str_ui_max(6, y, q->label, 55, true);
        } else {
            byok_gfx_str_ui_max(6, y, q->label, 55, false);
        }

        // Inline 42x8 mini sparkline right in the middle!
        draw_sparkline(q, 60, y - 1, 42, 8, false, false, false);

        if (q->valid) {
            // Right-aligned live price
            char ps[16];
            fmt_price(q->price, ps, sizeof(ps));
            int pw = byok_gfx_ui_width(ps);
            byok_gfx_str_ui(172 - pw, y, ps, false);

            // Compact % change pill
            bool up = (q->change >= -1e-6);
            char pct[16];
            snprintf(pct, sizeof(pct), "%+.1f%%", q->change_pct);
            int bw = 50;
            int bx = 180;
            int tw = (int)strlen(pct) * 4;
            int tx = bx + (bw - tw) / 2;
            if (up) {
                byok_gfx_fill_round_rect(bx, y - 2, bw, 9, 1, true);
                byok_gfx_str4x6(tx, y, pct, true);
            } else {
                byok_gfx_round_rect(bx, y - 2, bw, 9, 1, true);
                byok_gfx_str4x6(tx, y, pct, false);
            }
        } else {
            byok_gfx_str4x6(132, y, "SYNCING...", false);
        }
    }

    byok_gfx_scrollbar(236, 13, 53, s_st.count, vis, s_board_scroll);
    byok_gfx_hline(0, 69, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 72, "UP/DN:Pick   EXEC:Open Desk   PWR:Desk", BYOK_LCD_W - 4, false);
}

// ---------- View 3: 2x2 Live Quad Matrix + 25 FPS Scrolling Wall Street Tape ----------

static void build_tape_string(char *out, size_t sz) {
    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < s_st.count && pos + 32 < sz; i++) {
        const stock_quote_t *q = &s_st.items[i];
        int n = 0;
        if (q->valid) {
            char ps[16];
            fmt_price(q->price, ps, sizeof(ps));
            n = snprintf(out + pos, sz - pos, "%s %s %+.2f%%   |   ",
                         q->label, ps, q->change_pct);
        } else {
            n = snprintf(out + pos, sz - pos, "%s ---   |   ", q->label);
        }
        if (n > 0) pos += (size_t)n;
    }
    if (pos == 0) snprintf(out, sz, "TOMATOS MARKET WALL   |   ");
}

static void render_tape_quad(void) {
    byok_gfx_clear(true);

    int pages = (s_st.count + 3) / 4;
    if (pages < 1) pages = 1;
    if (s_quad_page >= pages) s_quad_page = 0;
    int base = s_quad_page * 4;

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "MARKET WALL %d/%d  [%s]",
             s_quad_page + 1, pages, stock_range_name(s_range));
    draw_top_strip(hdr, s_st.wifi_online);

    // 2x2 Quad Grid (y = 11..64 -> two 27px-tall rows, two 120px-wide cols)
    byok_gfx_vline(120, 11, 54, true);
    byok_gfx_hline(0, 38, BYOK_LCD_W, true);

    for (int slot = 0; slot < 4; slot++) {
        int idx = base + slot;
        if (idx >= s_st.count) continue;
        const stock_quote_t *q = &s_st.items[idx];
        int x0 = (slot & 1) ? 123 : 3;
        int y0 = (slot >= 2) ? 40 : 13;

        byok_gfx_str_ui_max(x0, y0, q->label, x0 + 62, false);

        if (q->valid) {
            // Top-right compact % pill
            bool up = (q->change >= -1e-6);
            char pct[16];
            snprintf(pct, sizeof(pct), "%+.1f%%", q->change_pct);
            int tw = (int)strlen(pct) * 4;
            int bx = x0 + 114 - (tw + 4);
            if (up) {
                byok_gfx_fill_round_rect(bx, y0 - 1, tw + 4, 8, 1, true);
                byok_gfx_str4x6(bx + 2, y0, pct, true);
            } else {
                byok_gfx_round_rect(bx, y0 - 1, tw + 4, 8, 1, true);
                byok_gfx_str4x6(bx + 2, y0, pct, false);
            }

            // Bottom-left crisp price + bottom-right 38x10 mini sparkline
            char ps[16];
            fmt_price(q->price, ps, sizeof(ps));
            byok_gfx_str6x8_n(x0, y0 + 12, ps, 11, false);
            draw_sparkline(q, x0 + 74, y0 + 10, 40, 12, false, false, true);
        } else {
            byok_gfx_str4x6(x0, y0 + 13, "SYNCING...", false);
        }
    }

    // Bottom 15px Inverted Wall Street Scrolling Ticker Tape (y = 65..79)
    byok_gfx_fill_rect(0, 65, BYOK_LCD_W, 15, true);

    char tape[512];
    build_tape_string(tape, sizeof(tape));
    int tw = byok_gfx_ui_width(tape);
    if (tw < 40) tw = 40;
    int ox = -(s_tape_x % tw);
    while (ox < BYOK_LCD_W) {
        byok_gfx_str_ui_clip(ox, 70, tape, 0, 66, BYOK_LCD_W - 1, 79, true);
        ox += tw;
    }
}

// ---------- Floating Quick Menu Overlay ----------

static void draw_menu_overlay(void) {
    const int mx = 44, my = 9, mw = 152, mh = 61;
    byok_gfx_fill_round_rect(mx + 2, my + 2, mw, mh, 3, true);
    byok_gfx_fill_round_rect(mx, my, mw, mh, 3, false);
    byok_gfx_round_rect(mx, my, mw, mh, 3, true);

    char items[5][36];
    snprintf(items[0], sizeof(items[0]), "View:   %s", VIEW_NAMES[s_view]);
    snprintf(items[1], sizeof(items[1]), "Range:  %s", stock_range_name(s_range));
    if (s_auto_cycle > 0) snprintf(items[2], sizeof(items[2]), "Cycle:  Every %ds", s_auto_cycle);
    else snprintf(items[2], sizeof(items[2]), "Cycle:  OFF");
    snprintf(items[3], sizeof(items[3]), "Refresh All Quotes");
    snprintf(items[4], sizeof(items[4]), "Return to TomatOS");

    for (int i = 0; i < 5; i++) {
        int y = my + 6 + i * 10;
        if (i == s_menu_sel) {
            byok_gfx_fill_round_rect(mx + 4, y - 1, mw - 8, 9, 2, true);
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, true);
        } else {
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, false);
        }
    }
}

static void render_frame(void) {
    switch (s_view) {
        case VIEW_DESK:  render_desk(); break;
        case VIEW_KLINE: render_kline(); break;
        case VIEW_BOARD: render_board(); break;
        case VIEW_TAPE:  render_tape_quad(); break;
        default:         render_desk(); break;
    }
    if (s_menu_open) draw_menu_overlay();
    byok_lcd_flush();
}

static int next_cycle_step(int cur) {
    for (int i = 0; i < 3; i++) {
        if (cur < CYCLE_STEPS[i]) return CYCLE_STEPS[i];
    }
    return CYCLE_STEPS[0];
}

static void stop_and_exit(bool power_off) {
    stock_net_stop();
    byok_sd_unmount();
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
    byok_led_set(BYOK_LED_BREATHE, 24, 16, 0);
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();
    byok_sd_mount();

    prefs_load();
    stock_net_start(s_range);
    stock_net_get_state(&s_st);
    if (s_auto_cycle == 0 && s_st.auto_cycle_sec > 0) s_auto_cycle = s_st.auto_cycle_sec;
    if (s_sel >= s_st.count) s_sel = 0;
    stock_net_set_priority(s_sel);

    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;
    s_last_cycle_ms = s_last_batt_ms;

    ESP_LOGI(TAG, "TomatOS Stock Ticker started (%d symbols, range=%s)",
             s_st.count, stock_range_name(s_range));

    uint32_t last_seq = 0;
    bool last_fetching = false;
    bool last_wifi = false;
    int64_t last_frame_ms = 0;

    render_frame();

    for (;;) {
        bool dirty = false;
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            s_last_cycle_ms = esp_timer_get_time() / 1000LL;

            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                stop_and_exit(false);
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                stop_and_exit(true);
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                byok_backlight_cycle();
                byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            } else if (s_menu_open) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_menu_open = false;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + 4) % 5;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + 1) % 5;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    switch (s_menu_sel) {
                        case 0:
                            s_view = (stk_view_t)((s_view + 1) % VIEW_COUNT);
                            prefs_save();
                            break;
                        case 1:
                            s_range = (stock_range_t)((s_range + 1) % STK_RANGE_COUNT);
                            stock_net_set_range(s_range);
                            prefs_save();
                            break;
                        case 2:
                            s_auto_cycle = next_cycle_step(s_auto_cycle);
                            prefs_save();
                            break;
                        case 3:
                            stock_net_trigger_refresh();
                            s_menu_open = false;
                            break;
                        case 4:
                            stop_and_exit(false);
                            break;
                    }
                    dirty = true;
                }
            } else {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    if (s_view != VIEW_DESK) {
                        s_view = VIEW_DESK;
                        prefs_save();
                        dirty = true;
                    } else {
                        stop_and_exit(false);
                    }
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_view == VIEW_TAPE) {
                        int pages = (s_st.count + 3) / 4;
                        if (pages > 1) s_quad_page = (s_quad_page + pages - 1) % pages;
                    } else if (s_st.count > 0) {
                        s_sel = (s_sel + s_st.count - 1) % s_st.count;
                        stock_net_set_priority(s_sel);
                        prefs_save();
                    }
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_view == VIEW_TAPE) {
                        int pages = (s_st.count + 3) / 4;
                        if (pages > 1) s_quad_page = (s_quad_page + 1) % pages;
                    } else if (s_st.count > 0) {
                        s_sel = (s_sel + 1) % s_st.count;
                        stock_net_set_priority(s_sel);
                        prefs_save();
                    }
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    if (s_view == VIEW_BOARD && s_st.count > 0) {
                        s_view = VIEW_DESK;
                        stock_net_set_priority(s_sel);
                        prefs_save();
                    } else {
                        s_menu_open = true;
                    }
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

        // Optional desk auto-carousel cycling
        if (!s_menu_open && s_auto_cycle > 0 && s_st.count > 1 &&
            (now_ms - s_last_cycle_ms) >= (int64_t)s_auto_cycle * 1000LL) {
            s_last_cycle_ms = now_ms;
            if (s_view == VIEW_TAPE) {
                int pages = (s_st.count + 3) / 4;
                if (pages > 1) s_quad_page = (s_quad_page + 1) % pages;
            } else {
                s_sel = (s_sel + 1) % s_st.count;
                stock_net_set_priority(s_sel);
            }
            dirty = true;
        }

        stock_net_get_state(&s_st);
        if (s_st.seq != last_seq || s_st.fetching != last_fetching || s_st.wifi_online != last_wifi) {
            last_seq = s_st.seq;
            last_fetching = s_st.fetching;
            last_wifi = s_st.wifi_online;
            dirty = true;
        }

        // Smooth 25 FPS Wall Street ticker tape scroll in VIEW_TAPE
        if (s_view == VIEW_TAPE && (now_ms - last_frame_ms) >= 40) {
            s_tape_x += 2;
            dirty = true;
        }

        if (dirty) {
            last_frame_ms = now_ms;
            render_frame();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
