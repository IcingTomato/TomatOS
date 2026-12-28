// TomatOS Paper Viz1090 — Live ADS-B Flight Radar Scope (05_Viz1090.bin)
// Built for PaperMono-Lite 480x800 E-Ink:
//  - Top half (460x460): Giant circular ATC Radar Scope with 3 range rings, compass ticks,
//    aircraft heading vectors, history trails, and callsign labels (includes PVG & SHA dual airports!).
//  - Bottom half: Live aircraft telemetry card + scrollable proximity departure/arrival board!
//  - E-Ink-friendly refresh cadence (updates cleanly whenever fresh ADS-B snapshot arrives, ~10-15s).
//  - Bottom touch dock: SECTOR (PVG/SHA/...) | RANGE | REFRESH | TOMATOS

#include "adsb_net.h"
#include "byok_bsp.h"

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

#define NVS_NS      "m5p_v1090"
#define DEG2RAD     0.017453292519943295f

static const int RANGE_STEPS[4] = {25, 50, 100, 150};

static adsb_snapshot_t     s_snap;
static int                 s_sector_idx = 0;
static int                 s_range_nm   = 50;
static int                 s_sel        = 0;
static int                 s_scroll     = 0;
static int                 s_batt_pct   = -1;
static byok_charge_state_t s_chg        = BYOK_CHG_DISCHARGE;

static void prefs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t sec = 0, rng = 50;
    if (nvs_get_i32(h, "sector", &sec) == ESP_OK && sec >= -1 && sec < ADSB_SECTOR_COUNT) s_sector_idx = (int)sec;
    if (nvs_get_i32(h, "range", &rng) == ESP_OK && rng >= 10 && rng <= 250) s_range_nm = (int)rng;
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "sector", (int32_t)s_sector_idx);
    nvs_set_i32(h, "range", (int32_t)s_range_nm);
    nvs_commit(h);
    nvs_close(h);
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

static void draw_dotted_circle(int cx, int cy, int r) {
    int x = r, y = 0, err = 1 - r, n = 0;
    while (x >= y) {
        if ((n & 3) == 0) {
            byok_gfx_pixel(cx + x, cy + y, true); byok_gfx_pixel(cx + y, cy + x, true);
            byok_gfx_pixel(cx - y, cy + x, true); byok_gfx_pixel(cx - x, cy + y, true);
            byok_gfx_pixel(cx - x, cy - y, true); byok_gfx_pixel(cx - y, cy - x, true);
            byok_gfx_pixel(cx + y, cy - x, true); byok_gfx_pixel(cx + x, cy - y, true);
        }
        y++; n++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
}

static void project_ll(double lat, double lon, int cx, int cy, float px_per_nm, int *ox, int *oy) {
    double cos_lat = cos(s_snap.center_lat * DEG2RAD);
    double dx_nm = (lon - s_snap.center_lon) * 60.0 * cos_lat;
    double dy_nm = (lat - s_snap.center_lat) * 60.0;
    *ox = cx + (int)lround(dx_nm * px_per_nm);
    *oy = cy - (int)lround(dy_nm * px_per_nm);
}

static void render_radar(void) {
    int sw = BYOK_LCD_W;
    byok_gfx_clear(true);

    // Top bar
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "VIZ1090  %s  %dNM  AC:%d",
             s_snap.sector_code[0] ? s_snap.sector_code : "AUTO",
             s_range_nm, s_snap.count);
    byok_gfx_str_ui_s_max(16, 14, hdr, sw - 176, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, s_snap.wifi_online, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_hline(16, 42, sw - 32, true);

    // Giant 444x444 Circular ATC Radar Scope (y = 50..494)
    int cx = sw / 2, cy = 272, rad = 212;
    float px_per_nm = (float)rad / (float)(s_range_nm > 0 ? s_range_nm : 50);

    byok_gfx_circle(cx, cy, rad, true);
    draw_dotted_circle(cx, cy, (rad * 2) / 3);
    draw_dotted_circle(cx, cy, rad / 3);
    // Crosshairs
    for (int p = -rad; p <= rad; p += 6) {
        byok_gfx_pixel(cx + p, cy, true);
        byok_gfx_pixel(cx, cy + p, true);
    }
    byok_gfx_str_ui_s(cx - 5, cy - rad + 6, "N", 2, false);
    byok_gfx_str_ui_s(cx - 5, cy + rad - 18, "S", 2, false);
    byok_gfx_str_ui_s(cx + rad - 16, cy - 6, "E", 2, false);
    byok_gfx_str_ui_s(cx - rad + 6, cy - 6, "W", 2, false);

    // Center airport crosshair square
    byok_gfx_rect(cx - 5, cy - 5, 11, 11, true);

    // Plot all aircraft with trail + heading vector + crisp callsign tag
    if (s_sel >= s_snap.count) s_sel = s_snap.count > 0 ? s_snap.count - 1 : 0;
    for (int i = 0; i < s_snap.count; i++) {
        const adsb_aircraft_t *a = &s_snap.ac[i];
        int ax = 0, ay = 0;
        project_ll(a->lat, a->lon, cx, cy, px_per_nm, &ax, &ay);
        int dx = ax - cx, dy = ay - cy;
        if (dx * dx + dy * dy > rad * rad) continue;

        // Trail dots
        for (int t = 0; t < a->trail_len; t++) {
            int tx = 0, ty = 0;
            project_ll(a->trail[t].lat, a->trail[t].lon, cx, cy, px_per_nm, &tx, &ty);
            if ((tx - cx) * (tx - cx) + (ty - cy) * (ty - cy) <= rad * rad) {
                byok_gfx_fill_rect(tx - 1, ty - 1, 2, 2, true);
            }
        }

        // Heading vector
        if (a->has_track) {
            float tr = a->track_deg * DEG2RAD;
            int hx = ax + (int)lroundf(sinf(tr) * 18.0f);
            int hy = ay - (int)lroundf(cosf(tr) * 18.0f);
            byok_gfx_line(ax, ay, hx, hy, true);
        }

        bool sel = (i == s_sel);
        if (sel) {
            byok_gfx_fill_rect(ax - 5, ay - 5, 11, 11, true);
            byok_gfx_rect(ax - 9, ay - 9, 19, 19, true);
        } else {
            byok_gfx_fill_rect(ax - 3, ay - 3, 7, 7, true);
        }

        // Compact callsign tag
        if (i < 16 || sel) {
            const char *cs = a->callsign[0] ? a->callsign : a->hex;
            byok_gfx_str4x6(ax + 7, ay - 6, cs, sel);
        }
    }

    // Divider & Selected Flight Detail + Traffic Table (y = 502..736)
    byok_gfx_hline(16, 498, sw - 32, true);

    if (s_snap.count == 0) {
        byok_gfx_str7x12_s(24, 540, s_snap.status[0] ? s_snap.status : "Scanning ADS-B...", 2, false);
    } else {
        const adsb_aircraft_t *sel_ac = &s_snap.ac[s_sel];
        char l1[72], l2[72];
        snprintf(l1, sizeof(l1), "%s  %s  %s->%s",
                 sel_ac->callsign[0] ? sel_ac->callsign : sel_ac->hex,
                 sel_ac->type_code[0] ? sel_ac->type_code : "---",
                 sel_ac->orig[0] ? sel_ac->orig : "?",
                 sel_ac->dest[0] ? sel_ac->dest : "?");
        snprintf(l2, sizeof(l2), "ALT %ldFT  GS %.0fKT  HDG %03.0f  DIST %.1fNM  SQK %s",
                 (long)(sel_ac->alt_ft >= 0 ? sel_ac->alt_ft : 0),
                 sel_ac->gs_kt, sel_ac->track_deg, sel_ac->dist_nm,
                 sel_ac->squawk[0] ? sel_ac->squawk : "----");
        byok_gfx_fill_round_rect(16, 506, sw - 32, 62, 6, true);
        byok_gfx_str_ui_s_max(28, 518, l1, sw - 28, 2, true);
        byok_gfx_str_ui_s_max(28, 544, l2, sw - 28, 2, true);

        // 4 visible proximity rows below (tap to lock aircraft!)
        const int vis = 4;
        if (s_sel < s_scroll) s_scroll = s_sel;
        if (s_sel >= s_scroll + vis) s_scroll = s_sel - vis + 1;
        for (int r = 0; r < vis; r++) {
            int idx = s_scroll + r;
            if (idx >= s_snap.count) break;
            const adsb_aircraft_t *a = &s_snap.ac[idx];
            int ry = 576 + r * 38;
            if (idx == s_sel) byok_gfx_fill_rect(16, ry + 4, 5, 28, true);
            char row[72];
            snprintf(row, sizeof(row), "%-8s %-4s %5ldFT %3.0fKT %4.1fNM",
                     a->callsign[0] ? a->callsign : a->hex,
                     a->type_code[0] ? a->type_code : "---",
                     (long)(a->alt_ft >= 0 ? a->alt_ft : 0), a->gs_kt, a->dist_nm);
            byok_gfx_str_ui_s_max(28, ry + 11, row, sw - 20, 2, false);
            for (int px = 20; px < sw - 20; px += 4) byok_gfx_pixel(px, ry + 36, true);
        }
    }

    char rng_lbl[16];
    snprintf(rng_lbl, sizeof(rng_lbl), "%d NM", s_range_nm);
    draw_bottom_dock(s_snap.sector_code[0] ? s_snap.sector_code : "SECTOR", rng_lbl, "REFRESH", "TOMATOS");
    byok_lcd_flush();
}

static void stop_and_exit(void) {
    adsb_net_stop();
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

    adsb_net_start(s_sector_idx, s_range_nm);
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();

    adsb_net_get_snapshot(&s_snap);
    render_radar();

    uint32_t last_seq = s_snap.seq;
    int64_t last_draw_ms = esp_timer_get_time() / 1000LL;

    for (;;) {
        bool dirty = false;

        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
            if (tev.kind == M5P_TOUCH_SWIPE_LEFT && s_snap.count > 0) {
                s_sel = (s_sel + 1) % s_snap.count; dirty = true;
            } else if (tev.kind == M5P_TOUCH_SWIPE_RIGHT && s_snap.count > 0) {
                s_sel = (s_sel + s_snap.count - 1) % s_snap.count; dirty = true;
            } else if (tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 58) {
                int slot = (tev.x * 4) / sw;
                if (slot == 0) {
                    s_sector_idx = (s_sector_idx + 1) % ADSB_SECTOR_COUNT;
                    adsb_net_set_sector(s_sector_idx);
                    prefs_save();
                    s_sel = s_scroll = 0;
                    dirty = true;
                } else if (slot == 1) {
                    int nxt = RANGE_STEPS[0];
                    for (int k = 0; k < 4; k++) if (RANGE_STEPS[k] > s_range_nm) { nxt = RANGE_STEPS[k]; break; }
                    s_range_nm = nxt;
                    adsb_net_set_range(s_range_nm);
                    prefs_save();
                    dirty = true;
                } else if (slot == 2) {
                    adsb_net_trigger_refresh();
                    byok_gfx_toast("VIZ1090", "Fetching live ADS-B...", "");
                    dirty = true;
                } else { stop_and_exit(); }
            } else if (tev.kind == M5P_TOUCH_TAP && tev.y >= 576 && tev.y < 576 + 4 * 38 && s_snap.count > 0) {
                int idx = s_scroll + (tev.y - 576) / 38;
                if (idx >= 0 && idx < s_snap.count) { s_sel = idx; dirty = true; }
            }
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER || bev.id == BYOK_BTN_POWER) stop_and_exit();
            else if (bev.id == BYOK_BTN_UP && s_snap.count > 0) { s_sel = (s_sel + s_snap.count - 1) % s_snap.count; dirty = true; }
            else if (bev.id == BYOK_BTN_DOWN && s_snap.count > 0) { s_sel = (s_sel + 1) % s_snap.count; dirty = true; }
            else if (bev.id == BYOK_BTN_EXECUTE) { adsb_net_trigger_refresh(); dirty = true; }
        }

        adsb_net_get_snapshot(&s_snap);
        int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (!dirty && s_snap.seq != last_seq && (now_ms - last_draw_ms) >= 8000) {
            last_seq = s_snap.seq;
            last_draw_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }

        if (dirty) {
            render_radar();
            last_seq = s_snap.seq;
            last_draw_ms = esp_timer_get_time() / 1000LL;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
