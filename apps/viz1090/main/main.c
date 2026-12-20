// TomatOS Viz1090 — Live ADS-B Flight Radar Scope (05_Viz1090.bin)
// Inspired by nmatsuda/viz1090, tailored for BYOK's 240x80 amber monochrome LCD:
//  - View 0 (RADAR):  Split-screen live ATC scope (range rings, sweep, trails, heading vectors) + telemetry strip
//  - View 1 (WIDE):   Full-width 240x70 panoramic radar scope
//  - View 2 (BOARD):  Scrollable traffic departure/proximity table (view1090 style)
//  - View 3 (VSD):    Vertical Situation Display (altitude vs distance airspace profile)
//
// Live data via opendata.adsb.fi (primary), api.adsb.lol (fallback), or local LAN dump1090/readsb JSON.
// 20 FPS dead-reckoning motion between network polls over 1 MHz HW I2C.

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

static const char *TAG = "viz1090";

#define NVS_NS      "byok_v1090"
#define DEG2RAD     0.017453292519943295f

typedef enum {
    VIEW_RADAR = 0,
    VIEW_WIDE  = 1,
    VIEW_BOARD = 2,
    VIEW_VSD   = 3,
    VIEW_COUNT = 4,
} viz_view_t;

static const char *VIEW_NAMES[VIEW_COUNT] = {"Radar", "Wide Map", "Board", "Alt VSD"};
static const int   RANGE_STEPS[4]         = {25, 50, 100, 150};

static adsb_snapshot_t     s_snap;
static viz_view_t          s_view        = VIEW_RADAR;
static int                 s_sector_idx  = 0;
static int                 s_range_nm    = 60;
static bool                s_sweep_on    = true;
static bool                s_menu_open   = false;
static int                 s_menu_sel    = 0;

static char                s_locked_hex[8] = "";
static int                 s_sel         = 0;
static int                 s_board_scroll = 0;

static int                 s_batt_pct    = -1;
static byok_charge_state_t s_chg         = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

static void prefs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0, sw = 1;
    int32_t sec = 0, rng = 60;
    if (nvs_get_u8(h, "view", &v) == ESP_OK && v < VIEW_COUNT) s_view = (viz_view_t)v;
    if (nvs_get_u8(h, "sweep", &sw) == ESP_OK) s_sweep_on = (sw != 0);
    if (nvs_get_i32(h, "sector", &sec) == ESP_OK && sec >= -1 && sec < ADSB_SECTOR_COUNT) {
        s_sector_idx = (int)sec;
    }
    if (nvs_get_i32(h, "range", &rng) == ESP_OK && rng >= 10 && rng <= 250) {
        s_range_nm = (int)rng;
    }
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "view", (uint8_t)s_view);
    nvs_set_u8(h, "sweep", s_sweep_on ? 1 : 0);
    nvs_set_i32(h, "sector", (int32_t)s_sector_idx);
    nvs_set_i32(h, "range", (int32_t)s_range_nm);
    nvs_commit(h);
    nvs_close(h);
}

// ---------- Clipped 1-bit vector primitives ----------

static inline void clip_px(int x, int y, int x0, int y0, int x1, int y1, bool ink) {
    if (x >= x0 && x <= x1 && y >= y0 && y <= y1) {
        byok_gfx_pixel(x, y, ink);
    }
}

static void clip_line(int ax, int ay, int bx, int by,
                      int x0, int y0, int x1, int y1,
                      bool ink, int dot_step) {
    int dx = abs(bx - ax), sx = ax < bx ? 1 : -1;
    int dy = -abs(by - ay), sy = ay < by ? 1 : -1;
    int err = dx + dy;
    int step = 0;
    for (;;) {
        if (dot_step <= 1 || (step % dot_step) == 0) {
            clip_px(ax, ay, x0, y0, x1, y1, ink);
        }
        if (ax == bx && ay == by) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; ax += sx; }
        if (e2 <= dx) { err += dx; ay += sy; }
        step++;
    }
}

static void clip_dotted_circle(int cx, int cy, int r, int x0, int y0, int x1, int y1, int stride) {
    if (r <= 1) return;
    int x = r, y = 0;
    int err = 1 - r;
    int n = 0;
    while (x >= y) {
        if (stride <= 1 || (n % stride) == 0) {
            clip_px(cx + x, cy + y, x0, y0, x1, y1, true);
            clip_px(cx + y, cy + x, x0, y0, x1, y1, true);
            clip_px(cx - y, cy + x, x0, y0, x1, y1, true);
            clip_px(cx - x, cy + y, x0, y0, x1, y1, true);
            clip_px(cx - x, cy - y, x0, y0, x1, y1, true);
            clip_px(cx - y, cy - x, x0, y0, x1, y1, true);
            clip_px(cx + y, cy - x, x0, y0, x1, y1, true);
            clip_px(cx + x, cy - y, x0, y0, x1, y1, true);
        }
        y++;
        n++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x + 1);
        }
    }
}

static void draw_up_arrow(int x, int y) {
    byok_gfx_pixel(x + 2, y, true);
    byok_gfx_hline(x + 1, y + 1, 3, true);
    byok_gfx_hline(x, y + 2, 5, true);
    byok_gfx_pixel(x + 2, y + 3, true);
    byok_gfx_pixel(x + 2, y + 4, true);
}

static void draw_dn_arrow(int x, int y) {
    byok_gfx_pixel(x + 2, y, true);
    byok_gfx_pixel(x + 2, y + 1, true);
    byok_gfx_hline(x, y + 2, 5, true);
    byok_gfx_hline(x + 1, y + 3, 3, true);
    byok_gfx_pixel(x + 2, y + 4, true);
}

static void draw_deg_glyph(int x, int y) {
    byok_gfx_pixel(x + 1, y, true);
    byok_gfx_pixel(x, y + 1, true);
    byok_gfx_pixel(x + 2, y + 1, true);
    byok_gfx_pixel(x + 1, y + 2, true);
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

// Keep target lock glued to the same aircraft hex across polls
static void sync_target_lock(void) {
    if (s_snap.count <= 0) {
        s_sel = 0;
        return;
    }
    if (s_locked_hex[0]) {
        for (int i = 0; i < s_snap.count; i++) {
            if (strcmp(s_snap.ac[i].hex, s_locked_hex) == 0) {
                s_sel = i;
                return;
            }
        }
    }
    if (s_sel >= s_snap.count) s_sel = 0;
    if (s_sel < 0) s_sel = 0;
    snprintf(s_locked_hex, sizeof(s_locked_hex), "%.7s", s_snap.ac[s_sel].hex);
}

static void select_aircraft_idx(int idx) {
    if (s_snap.count <= 0) return;
    while (idx < 0) idx += s_snap.count;
    idx %= s_snap.count;
    s_sel = idx;
    snprintf(s_locked_hex, sizeof(s_locked_hex), "%.7s", s_snap.ac[s_sel].hex);
}

// Dead-reckoned screen coordinates for an aircraft
static void project_ac_px(const adsb_aircraft_t *a,
                          double lat0, double lon0, double cos_lat0,
                          int cx, int cy, float px_per_nm, float dt_s,
                          int *out_x, int *out_y) {
    float dy_nm = (float)((a->lat - lat0) * 60.0);
    float dx_nm = (float)((a->lon - lon0) * 60.0 * cos_lat0);

    if (!a->on_ground && a->has_track && a->gs_kt > 25.0f && dt_s > 0.0f) {
        float nm = (a->gs_kt / 3600.0f) * dt_s;
        float rad = a->track_deg * DEG2RAD;
        dx_nm += nm * sinf(rad);
        dy_nm += nm * cosf(rad);
    }

    *out_x = cx + (int)lroundf(dx_nm * px_per_nm);
    *out_y = cy - (int)lroundf(dy_nm * px_per_nm);
}

typedef struct {
    int x0, y0, x1, y1;
} rect_i_t;

static bool rect_overlaps_any(const rect_i_t *r, const rect_i_t *arr, int n) {
    for (int i = 0; i < n; i++) {
        if (r->x0 <= arr[i].x1 + 1 && r->x1 >= arr[i].x0 - 1 &&
            r->y0 <= arr[i].y1 + 1 && r->y1 >= arr[i].y0 - 1) {
            return true;
        }
    }
    return false;
}

// Shared radar scope renderer (used by both Split-Screen Radar and Wide Map)
static void draw_radar_scope(int vx0, int vy0, int vx1, int vy1,
                             int max_labels, bool show_corner_hud,
                             int64_t now_ms) {
    int vw = vx1 - vx0 + 1;
    int vh = vy1 - vy0 + 1;
    int cx = vx0 + vw / 2;
    int cy = vy0 + vh / 2;
    int r_vert = (vh / 2) - 2;
    if (r_vert < 16) r_vert = 16;

    float rng_nm = (float)(s_snap.range_nm > 0 ? s_snap.range_nm : s_range_nm);
    float px_per_nm = (float)r_vert / rng_nm;

    // 1. Concentric dotted range rings (0.5x, 1.0x, 1.5x, 2.0x range across wide canvas)
    clip_dotted_circle(cx, cy, r_vert / 2, vx0, vy0, vx1, vy1, 3);
    clip_dotted_circle(cx, cy, r_vert, vx0, vy0, vx1, vy1, 2);
    if ((vw / 2) > r_vert + 8) {
        clip_dotted_circle(cx, cy, (r_vert * 3) / 2, vx0, vy0, vx1, vy1, 3);
        clip_dotted_circle(cx, cy, r_vert * 2, vx0, vy0, vx1, vy1, 4);
    }

    // Center crosshair + subtle cardinal ticks
    clip_line(cx - 3, cy, cx + 3, cy, vx0, vy0, vx1, vy1, true, 1);
    clip_line(cx, cy - 3, cx, cy + 3, vx0, vy0, vx1, vy1, true, 1);
    // Tiny 'N' indicator at top of outer vertical ring
    byok_gfx_fill_rect(cx - 2, vy0 + 1, 5, 7, false);
    byok_gfx_char4x6(cx - 1, vy0 + 1, 'N', false);

    // 2. Rotating subtle dotted radar sweep beam (1 revolution / 6s)
    if (s_sweep_on) {
        float sweep_rad = fmodf((float)(now_ms % 6000LL) * 0.06f, 360.0f) * DEG2RAD;
        int beam_r = (vw / 2) + 8;
        int bx = cx + (int)lroundf(sinf(sweep_rad) * (float)beam_r);
        int by = cy - (int)lroundf(cosf(sweep_rad) * (float)beam_r);
        clip_line(cx, cy, bx, by, vx0, vy0, vx1, vy1, true, 3);
    }

    double lat0 = s_snap.center_lat;
    double lon0 = s_snap.center_lon;
    double cos_lat0 = cos(lat0 * (double)DEG2RAD);
    if (cos_lat0 < 0.1) cos_lat0 = 0.1;

    // 2.5 Plot nearby hub airport beacons (e.g. PVG & SHA mutually visible on Shanghai scope!)
    for (int p = 1; p < ADSB_SECTOR_COUNT; p++) {
        const adsb_sector_preset_t *ap = adsb_get_preset(p);
        float ady = (float)((ap->lat - lat0) * 60.0);
        float adx = (float)((ap->lon - lon0) * 60.0 * cos_lat0);
        int ax = cx + (int)lroundf(adx * px_per_nm);
        int ay = cy - (int)lroundf(ady * px_per_nm);
        if (abs(ax - cx) <= 4 && abs(ay - cy) <= 4) continue; // skip center crosshair itself
        if (ax >= vx0 + 6 && ax <= vx1 - 18 && ay >= vy0 + 8 && ay <= vy1 - 8) {
            // Crisp tiny 'x' beacon + 3-letter IATA tag
            clip_px(ax - 1, ay - 1, vx0, vy0, vx1, vy1, true);
            clip_px(ax + 1, ay - 1, vx0, vy0, vx1, vy1, true);
            clip_px(ax,     ay,     vx0, vy0, vx1, vy1, true);
            clip_px(ax - 1, ay + 1, vx0, vy0, vx1, vy1, true);
            clip_px(ax + 1, ay + 1, vx0, vy0, vx1, vy1, true);
            byok_gfx_str4x6(ax + 3, ay - 2, ap->code, false);
        }
    }

    float dt_s = 0.0f;
    if (s_snap.last_ok_ms > 0 && now_ms > s_snap.last_ok_ms) {
        dt_s = (float)(now_ms - s_snap.last_ok_ms) / 1000.0f;
        if (dt_s > 12.0f) dt_s = 12.0f;
    }

    bool blink_phase = ((now_ms / 400LL) & 1) == 0;

    // 3. Draw trails + blips + velocity heading vectors
    int ac_px[ADSB_MAX_AC];
    int ac_py[ADSB_MAX_AC];
    bool ac_in[ADSB_MAX_AC];

    for (int i = 0; i < s_snap.count; i++) {
        const adsb_aircraft_t *a = &s_snap.ac[i];
        int px = 0, py = 0;
        project_ac_px(a, lat0, lon0, cos_lat0, cx, cy, px_per_nm, dt_s, &px, &py);
        ac_px[i] = px;
        ac_py[i] = py;
        ac_in[i] = (px >= vx0 + 2 && px <= vx1 - 2 && py >= vy0 + 2 && py <= vy1 - 2);

        // Breadcrumb dotted trail
        for (int t = 0; t < a->trail_len; t++) {
            float tdy = (float)(((double)a->trail[t].lat - lat0) * 60.0);
            float tdx = (float)(((double)a->trail[t].lon - lon0) * 60.0 * cos_lat0);
            int tx = cx + (int)lroundf(tdx * px_per_nm);
            int ty = cy - (int)lroundf(tdy * px_per_nm);
            clip_px(tx, ty, vx0 + 1, vy0 + 1, vx1 - 1, vy1 - 1, true);
        }

        if (!ac_in[i]) continue;

        bool locked = (i == s_sel);

        // Heading / ground-speed velocity leader vector
        if (a->has_track && !a->on_ground && a->gs_kt > 35.0f) {
            int vlen = 5 + (int)(a->gs_kt / 75.0f);
            if (vlen > 12) vlen = 12;
            float rad = a->track_deg * DEG2RAD;
            int vx = px + (int)lroundf(sinf(rad) * (float)vlen);
            int vy = py - (int)lroundf(cosf(rad) * (float)vlen);
            clip_line(px, py, vx, vy, vx0 + 1, vy0 + 1, vx1 - 1, vy1 - 1, true, 1);
        }

        // Blip symbol
        if (locked) {
            // Crisp 3x3 filled core + 7x7 ATC target lock corner brackets
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) clip_px(px + dx, py + dy, vx0, vy0, vx1, vy1, true);
            }
            // Corner brackets
            clip_px(px - 4, py - 4, vx0, vy0, vx1, vy1, true);
            clip_px(px - 3, py - 4, vx0, vy0, vx1, vy1, true);
            clip_px(px - 4, py - 3, vx0, vy0, vx1, vy1, true);

            clip_px(px + 4, py - 4, vx0, vy0, vx1, vy1, true);
            clip_px(px + 3, py - 4, vx0, vy0, vx1, vy1, true);
            clip_px(px + 4, py - 3, vx0, vy0, vx1, vy1, true);

            clip_px(px - 4, py + 4, vx0, vy0, vx1, vy1, true);
            clip_px(px - 3, py + 4, vx0, vy0, vx1, vy1, true);
            clip_px(px - 4, py + 3, vx0, vy0, vx1, vy1, true);

            clip_px(px + 4, py + 4, vx0, vy0, vx1, vy1, true);
            clip_px(px + 3, py + 4, vx0, vy0, vx1, vy1, true);
            clip_px(px + 4, py + 3, vx0, vy0, vx1, vy1, true);
        } else if (a->is_emergency && blink_phase) {
            // Flashing diamond for squawk 7500/7600/7700 / emergency
            clip_line(px, py - 3, px + 3, py, vx0, vy0, vx1, vy1, true, 1);
            clip_line(px + 3, py, px, py + 3, vx0, vy0, vx1, vy1, true, 1);
            clip_line(px, py + 3, px - 3, py, vx0, vy0, vx1, vy1, true, 1);
            clip_line(px - 3, py, px, py - 3, vx0, vy0, vx1, vy1, true, 1);
        } else if (a->is_military) {
            // Diamond blip for military traffic
            clip_px(px, py - 2, vx0, vy0, vx1, vy1, true);
            clip_px(px - 2, py, vx0, vy0, vx1, vy1, true);
            clip_px(px + 2, py, vx0, vy0, vx1, vy1, true);
            clip_px(px, py + 2, vx0, vy0, vx1, vy1, true);
            clip_px(px, py, vx0, vy0, vx1, vy1, true);
        } else if (a->on_ground) {
            // Hollow 3x3 square for ground traffic
            for (int d = -1; d <= 1; d++) {
                clip_px(px + d, py - 1, vx0, vy0, vx1, vy1, true);
                clip_px(px + d, py + 1, vx0, vy0, vx1, vy1, true);
            }
            clip_px(px - 1, py, vx0, vy0, vx1, vy1, true);
            clip_px(px + 1, py, vx0, vy0, vx1, vy1, true);
        } else {
            // Solid 3x3 blip for airborne traffic
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) clip_px(px + dx, py + dy, vx0, vy0, vx1, vy1, true);
            }
        }
    }

    // 4. Smart non-overlapping data tags (locked aircraft first, then closest aircraft)
    rect_i_t used[12];
    int used_n = 0;

    // Reserve top-left & bottom-left HUD boxes if shown
    if (show_corner_hud) {
        used[used_n++] = (rect_i_t){vx0, vy0, vx0 + 48, vy0 + 9};
        used[used_n++] = (rect_i_t){vx0, vy1 - 8, vx0 + 42, vy1};
    }
    // Reserve 'N' north label
    used[used_n++] = (rect_i_t){cx - 4, vy0, cx + 4, vy0 + 8};

    int placed = 0;
    for (int pass = 0; pass < 2 && placed < max_labels; pass++) {
        for (int i = 0; i < s_snap.count && placed < max_labels; i++) {
            bool is_lock = (i == s_sel);
            if ((pass == 0 && !is_lock) || (pass == 1 && is_lock)) continue;
            if (!ac_in[i]) continue;

            const adsb_aircraft_t *a = &s_snap.ac[i];
            char tag[18];
            if (is_lock) {
                snprintf(tag, sizeof(tag), "%.7s", a->callsign);
            } else if (a->alt_ft >= 1000) {
                snprintf(tag, sizeof(tag), "%.6s %d", a->callsign, (int)(a->alt_ft / 1000));
            } else {
                snprintf(tag, sizeof(tag), "%.6s", a->callsign);
            }

            int tw = (int)strlen(tag) * 4;
            int th = 7;

            // Try 4 candidate anchor quadrants around blip: right, left, above, below
            int px = ac_px[i], py = ac_py[i];
            int cand_x[4] = {px + 6, px - tw - 6, px - tw / 2, px - tw / 2};
            int cand_y[4] = {py - 3, py - 3,      py - 11,     py + 6};

            for (int c = 0; c < 4; c++) {
                int lx = cand_x[c];
                int ly = cand_y[c];
                if (lx < vx0 + 2 || lx + tw + 1 > vx1 - 1 || ly < vy0 + 2 || ly + th > vy1 - 1) {
                    continue;
                }
                rect_i_t r = {lx - 1, ly - 1, lx + tw + 1, ly + th};
                if (!rect_overlaps_any(&r, used, used_n)) {
                    if (is_lock) {
                        byok_gfx_fill_round_rect(lx - 1, ly - 1, tw + 2, 7, 1, true);
                        byok_gfx_str4x6(lx, ly, tag, true);
                    } else {
                        byok_gfx_fill_rect(lx - 1, ly - 1, tw + 2, 7, false);
                        byok_gfx_str4x6(lx, ly, tag, false);
                    }
                    if (used_n < 12) used[used_n++] = r;
                    placed++;
                    break;
                }
            }
        }
    }

    // 5. Crisp corner HUD overlays for Split-Screen Radar
    if (show_corner_hud) {
        char tl[24];
        snprintf(tl, sizeof(tl), "%s %dN", s_snap.sector_code, (int)rng_nm);
        int tlw = (int)strlen(tl) * 4 + 3;
        byok_gfx_fill_rect(vx0 + 1, vy0 + 1, tlw, 7, false);
        byok_gfx_str4x6(vx0 + 2, vy0 + 2, tl, false);

        char bl[24];
        if (s_snap.fetching && s_snap.count == 0) {
            snprintf(bl, sizeof(bl), "SCAN...");
        } else {
            snprintf(bl, sizeof(bl), "%d AC", s_snap.count);
        }
        int blw = (int)strlen(bl) * 4 + 3;
        byok_gfx_fill_rect(vx0 + 1, vy1 - 7, blw, 7, false);
        byok_gfx_str4x6(vx0 + 2, vy1 - 6, bl, false);
    }
}

static void render_radar_split(int64_t now_ms) {
    byok_gfx_clear(true);

    // Left 152x80 full-height ATC scope
    draw_radar_scope(0, 0, 151, 79, 4, true, now_ms);

    // Crisp vertical divider
    byok_gfx_vline(152, 0, 80, true);

    // Right 87x80 ATC Telemetry Data Strip (x = 153..239)
    const int sx = 155;
    if (s_snap.count > 0 && s_sel >= 0 && s_sel < s_snap.count) {
        const adsb_aircraft_t *a = &s_snap.ac[s_sel];

        // Inverted top flight callsign + aircraft type banner
        byok_gfx_fill_rect(153, 0, 87, 10, true);
        char hdr[28];
        if (a->type_code[0]) snprintf(hdr, sizeof(hdr), "%s %s", a->callsign, a->type_code);
        else snprintf(hdr, sizeof(hdr), "%s", a->callsign);
        byok_gfx_str_ui_max(sx, 2, hdr, 238, true);

        // Row 1: Route (ORIG->DEST) + Reg, or Reg + Squawk
        char r1[36];
        const char *id_str = a->reg[0] ? a->reg : a->hex;
        if (a->orig[0] || a->dest[0]) {
            snprintf(r1, sizeof(r1), "%s-%s %.7s",
                     a->orig[0] ? a->orig : "???",
                     a->dest[0] ? a->dest : "???",
                     id_str);
        } else if (a->squawk[0]) {
            snprintf(r1, sizeof(r1), "%-7.7s Q%s", id_str, a->squawk);
        } else {
            snprintf(r1, sizeof(r1), "%s", id_str);
        }
        byok_gfx_str4x6_n(sx, 13, r1, 20, false);

        // Row 2: Altitude + climb/descent indicator
        char alt_s[28];
        if (a->on_ground) {
            snprintf(alt_s, sizeof(alt_s), "GROUND");
        } else if (a->alt_ft >= 0) {
            snprintf(alt_s, sizeof(alt_s), "%ld ft", (long)a->alt_ft);
        } else {
            snprintf(alt_s, sizeof(alt_s), "ALT ---");
        }
        int aw = byok_gfx_str_ui_max(sx, 22, alt_s, 226, false);
        if (!a->on_ground && a->vrate_fpm > 250) {
            draw_up_arrow(sx + aw + 3, 22);
        } else if (!a->on_ground && a->vrate_fpm < -250) {
            draw_dn_arrow(sx + aw + 3, 22);
        }

        // Row 3: Ground Speed & Track
        char spd_s[32];
        if (a->has_track) {
            snprintf(spd_s, sizeof(spd_s), "%dkt  %03d", (int)lroundf(a->gs_kt), (int)lroundf(a->track_deg) % 360);
            int sw = byok_gfx_str_ui_max(sx, 33, spd_s, 233, false);
            draw_deg_glyph(sx + sw + 1, 33);
        } else {
            snprintf(spd_s, sizeof(spd_s), "%dkt  HDG---", (int)lroundf(a->gs_kt));
            byok_gfx_str_ui_max(sx, 33, spd_s, 238, false);
        }

        // Row 4: Distance & Bearing from center
        char dst_s[32];
        snprintf(dst_s, sizeof(dst_s), "%.1fNM  B%03d", a->dist_nm, (int)lroundf(a->brg_deg) % 360);
        int dw = byok_gfx_str_ui_max(sx, 43, dst_s, 233, false);
        draw_deg_glyph(sx + dw + 1, 43);

        // Row 5: Vertical rate + MIL/EMERG badge
        char vr_s[28];
        if (a->on_ground) {
            snprintf(vr_s, sizeof(vr_s), "TAXI / GND");
        } else if (abs(a->vrate_fpm) >= 120) {
            snprintf(vr_s, sizeof(vr_s), "%+ld fpm", (long)a->vrate_fpm);
        } else {
            snprintf(vr_s, sizeof(vr_s), "LEVEL");
        }
        byok_gfx_str4x6_n(sx, 55, vr_s, 14, false);

        if (a->is_emergency) {
            byok_gfx_fill_round_rect(214, 53, 23, 8, 1, true);
            byok_gfx_str4x6(216, 54, "EMERG", true);
        } else if (a->is_military) {
            byok_gfx_fill_round_rect(220, 53, 17, 8, 1, true);
            byok_gfx_str4x6(222, 54, "MIL", true);
        }
    } else {
        // Empty / Connecting / Quiet airspace status panel
        byok_gfx_fill_rect(153, 0, 87, 10, true);
        byok_gfx_str_ui_max(sx, 2, "VIZ1090", 238, true);

        byok_gfx_str_ui_max(sx, 14, s_snap.status, 238, false);
        char sec_s[28];
        snprintf(sec_s, sizeof(sec_s), "Sec: %s", s_snap.sector_code);
        byok_gfx_str4x6_n(sx, 26, sec_s, 20, false);

        if (s_snap.has_fix && s_snap.count == 0) {
            byok_gfx_str4x6(sx, 38, "0 AC in range", false);
            byok_gfx_str4x6(sx, 47, "EXEC -> Hub!", false);
            byok_gfx_str4x6(sx, 55, "HND/HKG/LHR..", false);
        } else {
            byok_gfx_str4x6(sx, 42, "EXEC: Menu", false);
            byok_gfx_str4x6(sx, 51, "PWR:  Exit", false);
        }
    }

    // Bottom-right status footer (target index + battery)
    byok_gfx_hline(153, 66, 87, true);
    char idx_s[28];
    if (s_snap.count > 0) snprintf(idx_s, sizeof(idx_s), "%d/%d", s_sel + 1, s_snap.count);
    else snprintf(idx_s, sizeof(idx_s), "EXEC");
    byok_gfx_str4x6(sx, 71, idx_s, false);

    // Compact right-aligned Wi-Fi + battery icon + pct
    int bx = 237;
    bool chg = (s_chg == BYOK_CHG_CHARGING);
    if (s_batt_pct >= 0) {
        char pb[16];
        snprintf(pb, sizeof(pb), "%d%%", s_batt_pct);
        int pw = (int)strlen(pb) * 4;
        bx -= pw;
        byok_gfx_str4x6(bx, 71, pb, false);
        bx -= 2;
    } else if (chg) {
        bx -= 12;
        byok_gfx_str4x6(bx, 71, "CHG", false);
        bx -= 2;
    }
    bx -= 15;
    byok_gfx_icon_battery(bx, 69, s_batt_pct >= 0 ? s_batt_pct : (chg ? 60 : 0), chg);
    if (chg) bx -= 5;
    int ww = s_snap.wifi_online ? 9 : 10;
    bx -= (3 + ww);
    byok_gfx_icon_wifi(bx, 69, s_snap.wifi_online);
}

static void render_wide_map(int64_t now_ms) {
    byok_gfx_clear(true);

    char hdr[64];
    if (s_snap.count > 0 && s_sel >= 0 && s_sel < s_snap.count) {
        const adsb_aircraft_t *a = &s_snap.ac[s_sel];
        if (a->on_ground) {
            snprintf(hdr, sizeof(hdr), "%s %dN %dAC  %s GND",
                     s_snap.sector_code, s_snap.range_nm, s_snap.count, a->callsign);
        } else if (a->alt_ft >= 0) {
            snprintf(hdr, sizeof(hdr), "%s %dN %dAC  %s FL%ld",
                     s_snap.sector_code, s_snap.range_nm, s_snap.count, a->callsign,
                     (long)(a->alt_ft / 100));
        } else {
            snprintf(hdr, sizeof(hdr), "%s %dN %dAC  %s",
                     s_snap.sector_code, s_snap.range_nm, s_snap.count, a->callsign);
        }
    } else {
        snprintf(hdr, sizeof(hdr), "WIDE %s %dNM  %s",
                 s_snap.sector_code, s_snap.range_nm, s_snap.status);
    }
    draw_top_strip(hdr, s_snap.wifi_online);
    draw_radar_scope(0, 11, 239, 79, 7, false, now_ms);
    if (s_snap.has_fix && s_snap.count == 0) {
        byok_gfx_fill_round_rect(54, 37, 132, 13, 2, false);
        byok_gfx_round_rect(54, 37, 132, 13, 2, true);
        byok_gfx_str4x6(62, 41, "0 AC HERE - EXEC: HUBS", false);
    }
}

static void render_board(void) {
    byok_gfx_clear(true);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "TRAFFIC %s (%d AC)", s_snap.sector_code, s_snap.count);
    draw_top_strip(hdr, s_snap.wifi_online);

    // Table header (crisp ATC columns with live route!)
    byok_gfx_str4x6(6, 12, "CALLSIGN TYPE ALT    SPD  HDG  DIST  ROUTE   REG", false);
    byok_gfx_hline(0, 19, BYOK_LCD_W, true);

    if (s_snap.count == 0) {
        byok_gfx_str_ui(10, 34, s_snap.status, false);
        byok_gfx_str_ui(10, 46, "Press EXEC to change sector / hub", false);
    } else {
        const int vis = 5;
        if (s_sel < s_board_scroll) s_board_scroll = s_sel;
        if (s_sel >= s_board_scroll + vis) s_board_scroll = s_sel - vis + 1;

        for (int row = 0; row < vis; row++) {
            int idx = s_board_scroll + row;
            if (idx >= s_snap.count) break;
            int y = 22 + row * 9;
            const adsb_aircraft_t *a = &s_snap.ac[idx];

            char alt_b[12];
            if (a->on_ground) snprintf(alt_b, sizeof(alt_b), "  GND ");
            else if (a->alt_ft >= 0) {
                char tr = (a->vrate_fpm > 250) ? '+' : (a->vrate_fpm < -250) ? '-' : ' ';
                snprintf(alt_b, sizeof(alt_b), "%5ld%c", (long)a->alt_ft, tr);
            } else {
                snprintf(alt_b, sizeof(alt_b), "  --- ");
            }

            char hdg_b[8];
            if (a->has_track) snprintf(hdg_b, sizeof(hdg_b), "%03d", (int)lroundf(a->track_deg) % 360);
            else snprintf(hdg_b, sizeof(hdg_b), "---");

            char rte_b[12];
            if (a->orig[0] || a->dest[0]) {
                snprintf(rte_b, sizeof(rte_b), "%.3s-%.3s",
                         a->orig[0] ? a->orig : "???",
                         a->dest[0] ? a->dest : "???");
            } else if (a->squawk[0]) {
                snprintf(rte_b, sizeof(rte_b), "Q%-4.4s  ", a->squawk);
            } else {
                snprintf(rte_b, sizeof(rte_b), "---    ");
            }

            char line[88];
            snprintf(line, sizeof(line), "%-8.8s %-4.4s %s %3dk %s %5.1fN %-7.7s %-7.7s",
                     a->callsign,
                     a->type_code[0] ? a->type_code : "----",
                     alt_b,
                     (int)lroundf(a->gs_kt),
                     hdg_b,
                     a->dist_nm,
                     rte_b,
                     a->reg[0] ? a->reg : a->hex);

            bool sel = (idx == s_sel);
            if (sel) {
                byok_gfx_fill_round_rect(3, y - 1, 229, 8, 1, true);
                byok_gfx_str4x6_n(6, y, line, 55, true);
            } else {
                byok_gfx_str4x6_n(6, y, line, 55, false);
            }
        }
        byok_gfx_scrollbar(236, 21, 45, s_snap.count, vis, s_board_scroll);
    }

    byok_gfx_hline(0, 69, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 72, "UP/DN:Pick   EXEC:Track on Radar   PWR:Radar", BYOK_LCD_W - 4, false);
}

static void render_vsd(void) {
    byok_gfx_clear(true);

    char hdr[56];
    if (s_snap.count > 0 && s_sel >= 0 && s_sel < s_snap.count) {
        const adsb_aircraft_t *a = &s_snap.ac[s_sel];
        snprintf(hdr, sizeof(hdr), "VSD %s  %s %ldft %.1fN",
                 s_snap.sector_code, a->callsign,
                 a->alt_ft >= 0 ? (long)a->alt_ft : 0L, a->dist_nm);
    } else {
        snprintf(hdr, sizeof(hdr), "ALT PROFILE %s  (%d AC)", s_snap.sector_code, s_snap.count);
    }
    draw_top_strip(hdr, s_snap.wifi_online);

    // Plot area x = 22..235, y = 14..67 (0..45,000 ft vertically, 0..range_nm*1.3 horizontally)
    const int gx0 = 22, gx1 = 235, gy0 = 14, gy1 = 67;
    byok_gfx_vline(gx0, gy0, gy1 - gy0 + 1, true);
    byok_gfx_hline(gx0, gy1, gx1 - gx0 + 1, true);

    static const int fls[4] = {10, 20, 30, 40}; // x1000 ft
    for (int f = 0; f < 4; f++) {
        int ty = gy1 - (fls[f] * (gy1 - gy0)) / 45;
        char lb[12];
        snprintf(lb, sizeof(lb), "%dk", fls[f]);
        byok_gfx_str4x6(2, ty - 2, lb, false);
        for (int x = gx0 + 2; x <= gx1; x += 5) byok_gfx_pixel(x, ty, true);
    }

    float max_d = (float)(s_snap.range_nm > 0 ? s_snap.range_nm : s_range_nm) * 1.25f;
    for (int t = 0; t <= 4; t++) {
        int tx = gx0 + (t * (gx1 - gx0)) / 4;
        byok_gfx_pixel(tx, gy1 + 1, true);
        char db[16];
        snprintf(db, sizeof(db), "%d", (int)lroundf((max_d * (float)t) / 4.0f));
        int tw = (int)strlen(db) * 4;
        int lx = tx - tw / 2;
        if (lx < gx0) lx = gx0;
        if (lx + tw > 238) lx = 238 - tw;
        byok_gfx_str4x6(lx, 71, db, false);
    }
    byok_gfx_str4x6(2, 71, "NM", false);

    // Plot each aircraft at (distance, altitude)
    rect_i_t used[8];
    int used_n = 0;
    for (int i = 0; i < s_snap.count; i++) {
        const adsb_aircraft_t *a = &s_snap.ac[i];
        if (a->alt_ft < 0 || a->dist_nm > max_d) continue;
        int px = gx0 + (int)lroundf((a->dist_nm / max_d) * (float)(gx1 - gx0));
        int alt_c = a->alt_ft;
        if (alt_c > 45000) alt_c = 45000;
        int py = gy1 - (alt_c * (gy1 - gy0)) / 45000;

        bool locked = (i == s_sel);
        if (locked) {
            byok_gfx_rect(px - 2, py - 2, 5, 5, true);
            byok_gfx_pixel(px, py, true);
        } else {
            byok_gfx_fill_rect(px - 1, py - 1, 3, 3, true);
        }

        // Tiny climb / descent pitch tick
        if (a->vrate_fpm > 250) {
            clip_line(px, py, px + 4, py - 4, gx0 + 1, gy0, gx1, gy1 - 1, true, 1);
        } else if (a->vrate_fpm < -250) {
            clip_line(px, py, px + 4, py + 4, gx0 + 1, gy0, gx1, gy1 - 1, true, 1);
        }

        if (locked || used_n < 5) {
            char tag[12];
            snprintf(tag, sizeof(tag), "%.6s", a->callsign);
            int tw = (int)strlen(tag) * 4;
            int lx = px + 5;
            int ly = py - 3;
            if (lx + tw > gx1) lx = px - tw - 4;
            if (ly < gy0) ly = gy0;
            if (ly + 6 > gy1) ly = gy1 - 6;
            rect_i_t r = {lx - 1, ly - 1, lx + tw + 1, ly + 6};
            if (locked || !rect_overlaps_any(&r, used, used_n)) {
                if (locked) {
                    byok_gfx_fill_round_rect(lx - 1, ly - 1, tw + 2, 7, 1, true);
                    byok_gfx_str4x6(lx, ly, tag, true);
                } else {
                    byok_gfx_fill_rect(lx - 1, ly - 1, tw + 2, 7, false);
                    byok_gfx_str4x6(lx, ly, tag, false);
                }
                if (used_n < 8) used[used_n++] = r;
            }
        }
    }
}

static void draw_menu_overlay(void) {
    const int mx = 42, my = 5, mw = 156, mh = 70;
    // Drop shadow + crisp white floating panel
    byok_gfx_fill_round_rect(mx + 2, my + 2, mw, mh, 3, true);
    byok_gfx_fill_round_rect(mx, my, mw, mh, 3, false);
    byok_gfx_round_rect(mx, my, mw, mh, 3, true);

    char items[6][36];
    snprintf(items[0], sizeof(items[0]), "View:   %s", VIEW_NAMES[s_view]);
    snprintf(items[1], sizeof(items[1]), "Range:  %d NM", s_range_nm);
    if (s_sector_idx == -1) {
        snprintf(items[2], sizeof(items[2]), "Sector: LAN dump1090");
    } else {
        const adsb_sector_preset_t *p = adsb_get_preset(s_sector_idx);
        snprintf(items[2], sizeof(items[2]), "Sector: %s (%s)", p->code, p->label);
    }
    snprintf(items[3], sizeof(items[3]), "Sweep:  %s", s_sweep_on ? "ON" : "OFF");
    snprintf(items[4], sizeof(items[4]), "Refresh Live Feed");
    snprintf(items[5], sizeof(items[5]), "Return to TomatOS");

    for (int i = 0; i < 6; i++) {
        int y = my + 5 + i * 10;
        if (i == s_menu_sel) {
            byok_gfx_fill_round_rect(mx + 4, y - 1, mw - 8, 9, 2, true);
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, true);
        } else {
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, false);
        }
    }
}

static void render_frame(int64_t now_ms) {
    switch (s_view) {
        case VIEW_RADAR: render_radar_split(now_ms); break;
        case VIEW_WIDE:  render_wide_map(now_ms); break;
        case VIEW_BOARD: render_board(); break;
        case VIEW_VSD:   render_vsd(); break;
        default:         render_radar_split(now_ms); break;
    }
    if (s_menu_open) {
        draw_menu_overlay();
    }
    byok_lcd_flush();
}

static void stop_and_exit(bool power_off) {
    adsb_net_stop();
    byok_sd_unmount();
    if (power_off) byok_power_off();
    else byok_return_to_launcher();
}

static int next_range_step(int cur) {
    for (int i = 0; i < 4; i++) {
        if (cur < RANGE_STEPS[i]) return RANGE_STEPS[i];
    }
    return RANGE_STEPS[0];
}

static int next_sector_idx(int cur) {
    int min_sec = adsb_has_lan_source() ? -1 : 0;
    int nxt = cur + 1;
    if (nxt >= ADSB_SECTOR_COUNT) nxt = min_sec;
    return nxt;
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
    byok_led_set(BYOK_LED_BREATHE, 24, 14, 0); // Warm ATC amber glow
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();
    byok_sd_mount();

    prefs_load();
    adsb_net_start(s_sector_idx, s_range_nm);
    adsb_net_get_snapshot(&s_snap);
    s_sector_idx = s_snap.sector_idx;
    s_range_nm = s_snap.range_nm;

    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;

    ESP_LOGI(TAG, "TomatOS Viz1090 started (sector=%s range=%dNM)", s_snap.sector_code, s_range_nm);

    int64_t last_frame_ms = 0;
    uint32_t last_seq = 0;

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
            } else if (s_menu_open) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_menu_open = false;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + 5) % 6;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + 1) % 6;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    switch (s_menu_sel) {
                        case 0:
                            s_view = (viz_view_t)((s_view + 1) % VIEW_COUNT);
                            prefs_save();
                            break;
                        case 1:
                            s_range_nm = next_range_step(s_range_nm);
                            adsb_net_set_range(s_range_nm);
                            prefs_save();
                            break;
                        case 2:
                            s_sector_idx = next_sector_idx(s_sector_idx);
                            s_locked_hex[0] = '\0';
                            s_sel = 0;
                            s_board_scroll = 0;
                            adsb_net_set_sector(s_sector_idx);
                            prefs_save();
                            break;
                        case 3:
                            s_sweep_on = !s_sweep_on;
                            prefs_save();
                            break;
                        case 4:
                            adsb_net_trigger_refresh();
                            s_menu_open = false;
                            break;
                        case 5:
                            stop_and_exit(false);
                            break;
                    }
                    dirty = true;
                }
            } else {
                // Normal live radar / board / VSD controls
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    if (s_view != VIEW_RADAR) {
                        s_view = VIEW_RADAR;
                        prefs_save();
                        dirty = true;
                    } else {
                        stop_and_exit(false);
                    }
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    select_aircraft_idx(s_sel - 1);
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    select_aircraft_idx(s_sel + 1);
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    if (s_view == VIEW_BOARD && s_snap.count > 0) {
                        // Track selected flight directly on Radar Scope
                        s_view = VIEW_RADAR;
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

        adsb_net_get_snapshot(&s_snap);
        if (s_snap.seq != last_seq) {
            last_seq = s_snap.seq;
            sync_target_lock();
            dirty = true;
        }

        // Smooth 20 FPS animation on radar views (sweep beam + live dead-reckoning), calm 4 FPS on tables
        int frame_ms = (s_view == VIEW_RADAR || s_view == VIEW_WIDE) ? 55 : 250;
        if (dirty || (now_ms - last_frame_ms) >= frame_ms) {
            last_frame_ms = now_ms;
            render_frame(now_ms);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
