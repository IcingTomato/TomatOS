// TomatOS Metro UI Launcher (Windows Phone 7 / Zune Metro Edition — metro-ui branch)
// Flashed into `factory` (0x10000). Launches any ESP32-S3 .bin from /sdcard/apps/ into `ota_0`.
// Hold LIGHT (GPIO 11) for 2s at boot from ANY app (even Origin FW) to return here!
//
// Metro Navigation (5 buttons):
//  - POWER (short): Flick right to next Pivot (apps -> tools -> system -> apps),
//                   or Back (<-) when inside any sub-screen
//  - POWER (long):  Power Off / Sleep
//  - UP / DOWN:     Scroll list smoothly
//  - EXECUTE:       Open / Launch / Toggle (hold on Apps to force-reflash)
//  - LIGHT:         Cycle backlight (hold for live Contrast / Bias calibrator)

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "byok_bsp.h"
#include "boot_dino.h"
#include "ui_anim.h"
#include "metro_ui.h"
#include "file_mgr.h"
#include "web_files.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define MAX_SD_APPS      24
#define METRO_LIST_Y0    23
#define METRO_CLIP_Y0    21
#define METRO_CLIP_Y1    79
#define METRO_ROW_1L     16   // Single-line stride (apps, tools -> 3.5 rows visible)
#define METRO_ROW_2L     22   // Two-line stride (system, wi-fi, bt -> 2.5 rows visible)

static const char *TAG = "tomatos_metro";

typedef enum {
    PIVOT_APPS = 0,
    PIVOT_TOOLS,
    PIVOT_SYSTEM,
    PIVOT_COUNT,
} metro_pivot_t;

static const char *const PIVOT_TABS[PIVOT_COUNT] = {
    "apps",
    "tools",
    "system",
};

typedef enum {
    SCR_PIVOT = 0,
    SCR_FILES,
    SCR_WIFI,
    SCR_WIFI_PASS,
    SCR_BT,
    SCR_CONTRAST,
    SCR_DISK,
    SCR_SYSINFO,
} screen_t;

typedef enum {
    TOOL_FILES = 0,
    TOOL_DISK,
    TOOL_ABOUT,
    TOOL_RESCAN,
    TOOL_POWEROFF,
    TOOL_COUNT,
} tool_item_t;

typedef enum {
    SET_THEME = 0,
    SET_WIFI_TOGGLE,
    SET_WIFI_SETUP,
    SET_BT_TOGGLE,
    SET_BT_SETUP,
    SET_BACKLIGHT,
    SET_CONTRAST,
    SET_ROM_DL,
    SET_COUNT,
} settings_item_t;

static QueueHandle_t s_key_q = NULL;
static byok_app_entry_t s_apps[MAX_SD_APPS];
static int s_app_count = 0;

static screen_t      s_scr   = SCR_PIVOT;
static metro_pivot_t s_pivot = PIVOT_APPS;
static int s_app_sel     = 0;
static int s_app_scroll  = 0;
static int s_tool_sel    = 0;
static int s_tool_scroll = 0;
static int s_set_sel     = 0;
static int s_set_scroll  = 0;

// Wi-Fi scan state
static byok_wifi_ap_t s_aps[16];
static int s_ap_count = 0;
static int s_wifi_sel = 0;
static int s_wifi_scroll = 0;
static char s_pass_ssid[33] = "";
static char s_pass_buf[65] = "";
static int  s_pass_len = 0;
static int  s_btn_char_idx = 0;
static const char BTN_CHARSET[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!@#$%^&*()-_=+.";

// BT scan state
static int s_bt_count = 0;
static int s_bt_sel = 0;
static int s_bt_scroll = 0;

// System settings state
static bool     s_dark_mode = true;
static bool     s_wifi_en   = true;
static bool     s_bt_en     = true;
static screen_t s_contrast_ret_scr = SCR_PIVOT;
static uint8_t  s_contrast_orig = BYOK_LCD_DEFAULT_CONTRAST;
static uint8_t  s_bias_orig = 1;

// Smooth Metro Physics: Pivot parallax + inertial scrolling
static ui_ease_t      s_pivot_hdr_x  = {0};
static ui_ease_t      s_pivot_body_x = {0};
static ui_list_anim_t s_apps_anim    = {0};
static ui_list_anim_t s_tools_anim   = {0};
static ui_list_anim_t s_set_anim     = {0};
static ui_list_anim_t s_wifi_anim    = {0};
static ui_list_anim_t s_bt_anim      = {0};
static ui_ease_t      s_ct_bar_anim  = {0};

// Cached battery state
static int s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;
static int64_t s_last_batt_ms = 0;

static void update_battery_cache(bool force) {
    int64_t now = esp_timer_get_time() / 1000LL;
    if (!force && (now - s_last_batt_ms) < 5000) return;
    s_last_batt_ms = now;
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
}

static void trigger_pivot_slide(int dir) {
    // Signature WP7 Pivot parallax: content moves faster than header (0.55x)
    ui_ease_snap(&s_pivot_hdr_x, (float)(dir * 46));
    ui_ease_set(&s_pivot_hdr_x, 0.0f);
    ui_ease_snap(&s_pivot_body_x, (float)(dir * 84));
    ui_ease_set(&s_pivot_body_x, 0.0f);
}

static void switch_pivot(metro_pivot_t next, int dir) {
    s_pivot = next;
    s_scr = SCR_PIVOT;
    trigger_pivot_slide(dir);
}

static void settings_item_info(int idx, const char **title, char *sub, size_t sub_sz, char *badge, size_t b_sz) {
    *title = "";
    sub[0] = '\0';
    badge[0] = '\0';
    switch (idx) {
        case SET_THEME:
            *title = "theme";
            snprintf(sub, sub_sz, "%s", s_dark_mode ? "dark" : "light");
            snprintf(badge, b_sz, "%s", s_dark_mode ? "DARK" : "LIGHT");
            break;
        case SET_WIFI_TOGGLE: {
            *title = "wi-fi";
            char ssid[33] = "";
            if (s_wifi_en && byok_wifi_is_connected() && byok_wifi_get_ssid(ssid, sizeof(ssid))) {
                snprintf(sub, sub_sz, "%.24s", ssid);
            } else {
                snprintf(sub, sub_sz, "%s", s_wifi_en ? "on" : "off");
            }
            snprintf(badge, b_sz, "%s", s_wifi_en ? "ON" : "OFF");
            break;
        }
        case SET_WIFI_SETUP: {
            *title = "wi-fi setup";
            char ip[20] = "";
            if (s_wifi_en && byok_wifi_is_connected() && byok_wifi_get_ip(ip, sizeof(ip))) {
                snprintf(sub, sub_sz, "%s", ip);
            } else {
                snprintf(sub, sub_sz, "scan 2.4ghz");
            }
            break;
        }
        case SET_BT_TOGGLE:
            *title = "bluetooth";
            if (s_bt_en && byok_ble_kb_is_connected()) {
                snprintf(sub, sub_sz, "%.24s", byok_ble_kb_connected_name());
            } else {
                snprintf(sub, sub_sz, "%s", s_bt_en ? "on" : "off");
            }
            snprintf(badge, b_sz, "%s", s_bt_en ? "ON" : "OFF");
            break;
        case SET_BT_SETUP:
            *title = "bt keyboard";
            snprintf(sub, sub_sz, "%s", byok_ble_kb_is_connected() ? "paired" : "pair or forget");
            break;
        case SET_BACKLIGHT:
            *title = "backlight";
            snprintf(sub, sub_sz, "%d%%", byok_backlight_get());
            snprintf(badge, b_sz, "%d%%", byok_backlight_get());
            break;
        case SET_CONTRAST:
            *title = "contrast";
            snprintf(sub, sub_sz, "0x%02x  bias %s",
                     byok_lcd_get_contrast(), byok_lcd_bias_str(byok_lcd_get_bias()));
            break;
        case SET_ROM_DL:
            *title = "rom flash";
            snprintf(sub, sub_sz, "usb bootloader");
            break;
    }
}

static void tool_item_info(int idx, const char **title, char *badge, size_t b_sz) {
    *title = "";
    badge[0] = '\0';
    switch (idx) {
        case TOOL_FILES:
            *title = "files";
            if (web_files_is_running()) snprintf(badge, b_sz, "WEB");
            break;
        case TOOL_DISK:
            *title = "disk mode";
            break;
        case TOOL_ABOUT:
            *title = "about";
            break;
        case TOOL_RESCAN:
            *title = "refresh apps";
            break;
        case TOOL_POWEROFF:
            *title = "power off";
            break;
    }
}

static void sync_list_anim(ui_list_anim_t *anim, int sel, int *scroll, int count, int vis, int row_h) {
    if (count <= 0) return;
    if (sel < *scroll) *scroll = sel;
    if (sel >= *scroll + vis) *scroll = sel - vis + 1;
    if (*scroll < 0) *scroll = 0;
    float ty = (float)(METRO_LIST_Y0 + (sel - *scroll) * row_h);
    ui_list_anim_target(anim, ty, 3.0f, (float)(*scroll * row_h));
}

static void sync_screen_targets(void) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) {
            sync_list_anim(&s_apps_anim, s_app_sel, &s_app_scroll, s_app_count, 3, METRO_ROW_1L);
        } else if (s_pivot == PIVOT_TOOLS) {
            sync_list_anim(&s_tools_anim, s_tool_sel, &s_tool_scroll, TOOL_COUNT, 3, METRO_ROW_1L);
        } else if (s_pivot == PIVOT_SYSTEM) {
            sync_list_anim(&s_set_anim, s_set_sel, &s_set_scroll, SET_COUNT, 2, METRO_ROW_2L);
        }
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        sync_list_anim(&s_wifi_anim, s_wifi_sel, &s_wifi_scroll, s_ap_count, 2, METRO_ROW_2L);
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        if (s_bt_sel >= total) s_bt_sel = total - 1;
        if (s_bt_sel < 0) s_bt_sel = 0;
        sync_list_anim(&s_bt_anim, s_bt_sel, &s_bt_scroll, total, 2, METRO_ROW_2L);
    } else if (s_scr == SCR_CONTRAST) {
        int pct = ((int)(byok_lcd_get_contrast() - 0x10) * 100) / (0xC0 - 0x10);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        ui_ease_set(&s_ct_bar_anim, (float)pct);
    }
}

static bool step_active_anim(float dt) {
    sync_screen_targets();
    bool act = false;
    act |= ui_ease_step(&s_pivot_hdr_x, dt, 16.0f);
    act |= ui_ease_step(&s_pivot_body_x, dt, 18.0f);
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) act |= ui_list_anim_step(&s_apps_anim, dt);
        else if (s_pivot == PIVOT_TOOLS) act |= ui_list_anim_step(&s_tools_anim, dt);
        else if (s_pivot == PIVOT_SYSTEM) act |= ui_list_anim_step(&s_set_anim, dt);
    } else if (s_scr == SCR_FILES) {
        act |= file_mgr_anim_step(dt);
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        act |= ui_list_anim_step(&s_wifi_anim, dt);
    } else if (s_scr == SCR_BT) {
        act |= ui_list_anim_step(&s_bt_anim, dt);
    } else if (s_scr == SCR_CONTRAST) {
        act |= ui_ease_step(&s_ct_bar_anim, dt, 22.0f);
    }
    return act;
}

static void flash_progress_cb(int pct, uint32_t written, uint32_t total, const char *stage) {
    byok_gfx_clear(true);
    metro_draw_sub_header("loading", NULL, 0,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_str_ui_max(6, 26, stage ? stage : "flashing...", BYOK_LCD_W - 6, false);
    byok_gfx_rect(6, 39, 228, 8, true);
    int fw = (224 * pct) / 100;
    if (fw > 0) byok_gfx_fill_rect(8, 41, fw, 4, true);

    char info[48];
    snprintf(info, sizeof(info), "%d%%   %lu / %lu kb",
             pct, (unsigned long)(written / 1024), (unsigned long)(total / 1024));
    byok_gfx_str_ui(6, 54, info, false);
    byok_gfx_str4x6(6, 71, "HOLD LIGHT 2S AT BOOT = TOMATOS", false);
    byok_lcd_flush();

    uint8_t g = (uint8_t)((pct * 36) / 100);
    uint8_t b = (uint8_t)(((100 - pct) * 36) / 100);
    byok_led_set(BYOK_LED_SOLID, 0, g, b);
}

static void refresh_apps(void) {
    if (!byok_sd_is_mounted()) byok_sd_mount();
    if (byok_sd_is_mounted()) {
        byok_sd_ensure_dirs();
        s_app_count = byok_ota_scan_apps(s_apps, MAX_SD_APPS);
    } else {
        s_app_count = 0;
    }
    if (s_app_sel >= s_app_count) s_app_sel = s_app_count > 0 ? s_app_count - 1 : 0;
    if (s_app_sel < 0) s_app_sel = 0;
}

// ---------- Pivot Renderers ----------

static void render_pivot_apps(int bx) {
    if (s_app_count == 0) {
        metro_item_str_clip(7 + bx, 28, "no apps", 0, METRO_CLIP_Y0, BYOK_LCD_W, METRO_CLIP_Y1, false, false);
        byok_gfx_str_ui_clip(7 + bx, 44, "copy .bin into /apps/", 0, METRO_CLIP_Y0, BYOK_LCD_W, METRO_CLIP_Y1, false);
        return;
    }
    int sy = ui_roundi(s_apps_anim.scroll_y.val);
    for (int i = 0; i < s_app_count; i++) {
        int y = METRO_LIST_Y0 + i * METRO_ROW_1L - sy;
        const byok_app_entry_t *a = &s_apps[i];
        char low_name[40], badge[12] = "";
        metro_to_lower(a->name, low_name, sizeof(low_name));
        if (!a->valid_esp32s3) snprintf(badge, sizeof(badge), "BAD");
        else if (a->is_cached_in_ota0) snprintf(badge, sizeof(badge), "FAST");
        metro_draw_single_item(y, bx, low_name, badge, (i == s_app_sel), METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    if (s_apps_anim.inited) {
        metro_draw_accent_bar(ui_roundi(s_apps_anim.cur_y.val), 12, bx, METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    metro_scrollbar(238, 23, 53, (float)s_app_count, 3.5f, s_apps_anim.scroll_y.val / (float)METRO_ROW_1L);
}

static void render_pivot_tools(int bx) {
    int sy = ui_roundi(s_tools_anim.scroll_y.val);
    for (int i = 0; i < TOOL_COUNT; i++) {
        int y = METRO_LIST_Y0 + i * METRO_ROW_1L - sy;
        const char *title = "";
        char badge[12] = "";
        tool_item_info(i, &title, badge, sizeof(badge));
        metro_draw_single_item(y, bx, title, badge, (i == s_tool_sel), METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    if (s_tools_anim.inited) {
        metro_draw_accent_bar(ui_roundi(s_tools_anim.cur_y.val), 12, bx, METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    metro_scrollbar(238, 23, 53, (float)TOOL_COUNT, 3.5f, s_tools_anim.scroll_y.val / (float)METRO_ROW_1L);
}

static void render_pivot_system(int bx) {
    int sy = ui_roundi(s_set_anim.scroll_y.val);
    for (int i = 0; i < SET_COUNT; i++) {
        int y = METRO_LIST_Y0 + i * METRO_ROW_2L - sy;
        const char *title = "";
        char sub[48], badge[12];
        settings_item_info(i, &title, sub, sizeof(sub), badge, sizeof(badge));
        metro_draw_two_line_item(y, bx, title, sub, badge, (i == s_set_sel), METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    if (s_set_anim.inited) {
        metro_draw_accent_bar(ui_roundi(s_set_anim.cur_y.val), 18, bx, METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    metro_scrollbar(238, 23, 53, (float)SET_COUNT, 2.5f, s_set_anim.scroll_y.val / (float)METRO_ROW_2L);
}

static void render_pivot_screen(void) {
    byok_gfx_clear(true);
    sync_screen_targets();

    int hx = ui_roundi(s_pivot_hdr_x.val);
    int bx = ui_roundi(s_pivot_body_x.val);
    metro_draw_pivot_header(PIVOT_TABS, PIVOT_COUNT, (int)s_pivot, hx,
                            byok_wifi_is_connected(),
                            byok_ble_kb_is_connected(),
                            s_batt_pct,
                            s_chg == BYOK_CHG_CHARGING);

    switch (s_pivot) {
        case PIVOT_APPS:   render_pivot_apps(bx); break;
        case PIVOT_TOOLS:  render_pivot_tools(bx); break;
        case PIVOT_SYSTEM: render_pivot_system(bx); break;
        default: break;
    }
    byok_lcd_flush();
}

// ---------- Sub-Screen Renderers ----------

static void render_wifi(void) {
    byok_gfx_clear(true);
    int hx = ui_roundi(s_pivot_hdr_x.val);
    int bx = ui_roundi(s_pivot_body_x.val);
    metro_draw_sub_header("wi-fi", "networks", hx,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    if (s_ap_count == 0) {
        metro_item_str_clip(7 + bx, 28, "no networks", 0, METRO_CLIP_Y0, BYOK_LCD_W, METRO_CLIP_Y1, false, false);
        byok_gfx_str_ui_clip(7 + bx, 44, "press exec to scan", 0, METRO_CLIP_Y0, BYOK_LCD_W, METRO_CLIP_Y1, false);
    } else {
        sync_screen_targets();
        int sy = ui_roundi(s_wifi_anim.scroll_y.val);
        for (int i = 0; i < s_ap_count; i++) {
            int y = METRO_LIST_Y0 + i * METRO_ROW_2L - sy;
            char sub[36], badge[16];
            snprintf(sub, sizeof(sub), "%s", s_aps[i].secure ? "secured" : "open");
            snprintf(badge, sizeof(badge), "%ddB", s_aps[i].rssi);
            metro_draw_two_line_item(y, bx, s_aps[i].ssid, sub, badge, (i == s_wifi_sel), METRO_CLIP_Y0, METRO_CLIP_Y1);
        }
        if (s_wifi_anim.inited) {
            metro_draw_accent_bar(ui_roundi(s_wifi_anim.cur_y.val), 18, bx, METRO_CLIP_Y0, METRO_CLIP_Y1);
        }
        metro_scrollbar(238, 23, 53, (float)s_ap_count, 2.5f, s_wifi_anim.scroll_y.val / (float)METRO_ROW_2L);
    }
    byok_lcd_flush();
}

static void render_wifi_pass(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("password", s_pass_ssid, 0,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    byok_gfx_rect(6, 26, 228, 14, true);
    int vis_start = (s_pass_len > 38) ? (s_pass_len - 38) : 0;
    int cx = byok_gfx_str_ui_max(10, 30, s_pass_buf + vis_start, 228, false);
    if (cx < 230) byok_gfx_fill_rect(cx, 29, 2, 8, true);

    char picker[64];
    snprintf(picker, sizeof(picker), "char [%c]  up/dn:pick  exec:+  light:del",
             BTN_CHARSET[s_btn_char_idx]);
    byok_gfx_str_ui_max(6, 48, picker, BYOK_LCD_W - 6, false);
    byok_gfx_str4x6(6, 69, "HOLD EXEC / ENTER: JOIN    PWR / ESC: BACK", false);
    byok_lcd_flush();
}

static void render_bt(void) {
    byok_gfx_clear(true);
    int hx = ui_roundi(s_pivot_hdr_x.val);
    int bx = ui_roundi(s_pivot_body_x.val);
    metro_draw_sub_header("bluetooth", "devices", hx,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    int total = 2 + s_bt_count;
    sync_screen_targets();
    int sy = ui_roundi(s_bt_anim.scroll_y.val);

    for (int i = 0; i < total; i++) {
        int y = METRO_LIST_Y0 + i * METRO_ROW_2L - sy;
        char title[40], sub[52];
        if (i == 0) {
            snprintf(title, sizeof(title), "scan keyboards");
            snprintf(sub, sizeof(sub), "pairing mode (5s)");
        } else if (i == 1) {
            snprintf(title, sizeof(title), "forget saved");
            if (byok_ble_kb_is_connected()) {
                snprintf(sub, sizeof(sub), "%.28s", byok_ble_kb_connected_name());
            } else {
                char saved[36] = "";
                if (byok_ble_kb_has_saved(saved, sizeof(saved))) {
                    snprintf(sub, sizeof(sub), "%.30s", saved);
                } else {
                    snprintf(sub, sizeof(sub), "none");
                }
            }
        } else {
            metro_to_lower(byok_ble_kb_scan_name(i - 2), title, sizeof(title));
            snprintf(sub, sizeof(sub), "pair keyboard");
        }
        metro_draw_two_line_item(y, bx, title, sub, "", (i == s_bt_sel), METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    if (s_bt_anim.inited) {
        metro_draw_accent_bar(ui_roundi(s_bt_anim.cur_y.val), 18, bx, METRO_CLIP_Y0, METRO_CLIP_Y1);
    }
    metro_scrollbar(238, 23, 53, (float)total, 2.5f, s_bt_anim.scroll_y.val / (float)METRO_ROW_2L);
    byok_lcd_flush();
}

static void render_contrast(void) {
    uint8_t c = byok_lcd_get_contrast();
    uint8_t br = byok_lcd_get_bias();
    int disp_pct = ui_roundi(s_ct_bar_anim.val);
    if (disp_pct < 0) disp_pct = 0;
    if (disp_pct > 100) disp_pct = 100;

    byok_gfx_clear(true);
    char peek[20];
    snprintf(peek, sizeof(peek), "0x%02x", c);
    metro_draw_sub_header("contrast", peek, 0,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    byok_gfx_fill_rect(6, 28, 26, 10, true);
    byok_gfx_rect(38, 28, 196, 10, true);
    int fw = (192 * disp_pct) / 100;
    if (fw > 0) byok_gfx_fill_rect(40, 30, fw, 6, true);

    char sub[56];
    snprintf(sub, sizeof(sub), "vbias 0x%02X   bias %s", c, byok_lcd_bias_str(br));
    byok_gfx_str_ui_max(6, 46, sub, BYOK_LCD_W - 6, false);
    byok_gfx_str4x6(6, 69, "UP/DN: LEVEL  LIGHT: BIAS  EXEC: SAVE  PWR: BACK", false);
    byok_lcd_flush();
}

static void render_sysinfo(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("about", "device", 0,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int mv = byok_power_battery_mv();

    char l1[64], l2[64], l3[64], l4[64];
    snprintf(l1, sizeof(l1), "tomatos v%s metro  esp32-s3 16mb / 2mb", BYOK_OS_VERSION);
    if (s_chg == BYOK_CHG_FULL) {
        snprintf(l2, sizeof(l2), "mac %02x:%02x:%02x:%02x:%02x:%02x  100%% full",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else if (s_chg == BYOK_CHG_CHARGING) {
        snprintf(l2, sizeof(l2), "mac %02x:%02x:%02x:%02x:%02x:%02x  charging",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(l2, sizeof(l2), "mac %02x:%02x:%02x:%02x:%02x:%02x  %d%% %.2fv",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                 s_batt_pct, mv > 0 ? (mv / 1000.0f) : 0.0f);
    }

    char ip[20] = "offline", ssid[33] = "-";
    byok_wifi_get_ip(ip, sizeof(ip));
    byok_wifi_get_ssid(ssid, sizeof(ssid));
    snprintf(l3, sizeof(l3), "wi-fi %.18s  ip %s", ssid, ip);

    uint32_t tot_mb = 0, free_mb = 0;
    if (byok_sd_space_mb(&tot_mb, &free_mb)) {
        snprintf(l4, sizeof(l4), "sd %lu/%lu mb  %d apps  ram %lu kb",
                 (unsigned long)free_mb, (unsigned long)tot_mb, s_app_count,
                 (unsigned long)(esp_get_free_heap_size() / 1024));
    } else {
        snprintf(l4, sizeof(l4), "sd no card  ram %lu kb",
                 (unsigned long)(esp_get_free_heap_size() / 1024));
    }

    byok_gfx_str_ui_max(6, 26, l1, BYOK_LCD_W - 6, false);
    byok_gfx_str_ui_max(6, 38, l2, BYOK_LCD_W - 6, false);
    byok_gfx_str_ui_max(6, 50, l3, BYOK_LCD_W - 6, false);
    byok_gfx_str_ui_max(6, 62, l4, BYOK_LCD_W - 6, false);
    byok_lcd_flush();
}

static void render_disk(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("disk mode", "usb", 0,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_str_ui(6, 28, "microsd card mounted on usb-c", false);
    byok_gfx_str_ui(6, 42, "copy .bin to /apps/ then eject safely", false);
    byok_gfx_str4x6(6, 69, "PRESS POWER OR EXEC TO REBOOT", false);
    byok_lcd_flush();
}

static void render_current(void) {
    update_battery_cache(false);
    switch (s_scr) {
        case SCR_PIVOT:     render_pivot_screen(); break;
        case SCR_FILES:
            file_mgr_render(byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                            s_batt_pct, s_chg == BYOK_CHG_CHARGING);
            break;
        case SCR_WIFI:      render_wifi(); break;
        case SCR_WIFI_PASS: render_wifi_pass(); break;
        case SCR_BT:        render_bt(); break;
        case SCR_CONTRAST:  render_contrast(); break;
        case SCR_SYSINFO:   render_sysinfo(); break;
        case SCR_DISK:      render_disk(); break;
    }
}

// ---------- Actions ----------

static void do_wifi_connect(const char *ssid, const char *pass) {
    metro_toast("WI-FI", "connecting...", ssid);
    byok_led_set(BYOK_LED_BLINK, 0, 20, 40);
    byok_ble_kb_set_wifi_priority(true);
    esp_err_t e = byok_wifi_connect(ssid, pass, 12000);
    byok_ble_kb_set_wifi_priority(false);
    if (e == ESP_OK) {
        byok_wifi_save_cred(ssid, pass);
        char ip[24] = "";
        byok_wifi_get_ip(ip, sizeof(ip));
        byok_led_flash(0, 40, 0, 900);
        metro_toast("WI-FI CONNECTED", ip, "saved for all sd apps");
        vTaskDelay(pdMS_TO_TICKS(1400));
        switch_pivot(PIVOT_SYSTEM, -1);
    } else {
        byok_led_flash(40, 0, 0, 900);
        metro_toast("WI-FI FAILED", "check password / 2.4ghz", "");
        vTaskDelay(pdMS_TO_TICKS(1600));
        s_scr = SCR_WIFI;
    }
    byok_led_set(BYOK_LED_BREATHE, 20, 12, 0);
}

static void launch_app_index(int idx, bool force_reflash) {
    if (idx < 0 || idx >= s_app_count) return;
    web_files_stop();
    char err[64] = "";
    esp_err_t e = byok_ota_launch_app(&s_apps[idx], force_reflash, flash_progress_cb, err, sizeof(err));
    if (e != ESP_OK) {
        byok_led_flash(45, 0, 0, 1200);
        metro_toast("LAUNCH ERROR", err, "press any button");
        vTaskDelay(pdMS_TO_TICKS(1800));
        byok_led_set(BYOK_LED_BREATHE, 20, 12, 0);
        render_current();
    }
}

static void open_wifi_setup(void) {
    if (!s_wifi_en) {
        s_wifi_en = true;
        byok_settings_save_wifi_enabled(true);
    }
    s_scr = SCR_WIFI;
    metro_toast("WI-FI", "scanning 2.4ghz networks...", "");
    byok_ble_kb_set_wifi_priority(true);
    s_ap_count = byok_wifi_scan(s_aps, 16);
    byok_ble_kb_set_wifi_priority(false);
    s_wifi_sel = 0;
    s_wifi_scroll = 0;
    ui_list_anim_reset(&s_wifi_anim);
    trigger_pivot_slide(1);
}

static void enter_disk_mode(void) {
    web_files_stop();
    metro_toast("USB DISK MODE", "switching usb-c to storage...", "wait 1s");
    if (byok_sd_enter_disk_mode() == ESP_OK) {
        byok_led_set(BYOK_LED_BREATHE, 0, 32, 32);
        s_scr = SCR_DISK;
    } else {
        metro_toast("DISK ERROR", "no microsd card mounted", "");
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}

static void handle_action_up(void) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) {
            s_app_sel = (s_app_sel + s_app_count - 1) % s_app_count;
        } else if (s_pivot == PIVOT_TOOLS) {
            s_tool_sel = (s_tool_sel + TOOL_COUNT - 1) % TOOL_COUNT;
        } else if (s_pivot == PIVOT_SYSTEM) {
            s_set_sel = (s_set_sel + SET_COUNT - 1) % SET_COUNT;
        }
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + s_ap_count - 1) % s_ap_count;
    } else if (s_scr == SCR_WIFI_PASS) {
        int n = (int)strlen(BTN_CHARSET);
        s_btn_char_idx = (s_btn_char_idx + n - 1) % n;
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + total - 1) % total;
    } else if (s_scr == SCR_CONTRAST) {
        int v = (int)byok_lcd_get_contrast() + 2;
        if (v > 0xC0) v = 0xC0;
        byok_lcd_set_contrast((uint8_t)v);
    }
}

static void handle_action_down(void) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) {
            s_app_sel = (s_app_sel + 1) % s_app_count;
        } else if (s_pivot == PIVOT_TOOLS) {
            s_tool_sel = (s_tool_sel + 1) % TOOL_COUNT;
        } else if (s_pivot == PIVOT_SYSTEM) {
            s_set_sel = (s_set_sel + 1) % SET_COUNT;
        }
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + 1) % s_ap_count;
    } else if (s_scr == SCR_WIFI_PASS) {
        int n = (int)strlen(BTN_CHARSET);
        s_btn_char_idx = (s_btn_char_idx + 1) % n;
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + 1) % total;
    } else if (s_scr == SCR_CONTRAST) {
        int v = (int)byok_lcd_get_contrast() - 2;
        if (v < 0x10) v = 0x10;
        byok_lcd_set_contrast((uint8_t)v);
    }
}

static void handle_action_exec(bool long_press) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS) {
            launch_app_index(s_app_sel, long_press);
        } else if (s_pivot == PIVOT_TOOLS) {
            switch (s_tool_sel) {
                case TOOL_FILES:
                    file_mgr_open();
                    s_scr = SCR_FILES;
                    break;
                case TOOL_DISK:
                    enter_disk_mode();
                    break;
                case TOOL_ABOUT:
                    update_battery_cache(true);
                    s_scr = SCR_SYSINFO;
                    break;
                case TOOL_RESCAN:
                    refresh_apps();
                    metro_toast("APPS", "rescan complete", "");
                    vTaskDelay(pdMS_TO_TICKS(600));
                    break;
                case TOOL_POWEROFF:
                    web_files_stop();
                    byok_power_off();
                    break;
            }
        } else if (s_pivot == PIVOT_SYSTEM) {
            switch (s_set_sel) {
                case SET_THEME:
                    s_dark_mode = !s_dark_mode;
                    byok_lcd_set_dark_mode(s_dark_mode);
                    byok_settings_save_dark_mode(s_dark_mode);
                    break;
                case SET_WIFI_TOGGLE:
                    if (s_wifi_en) {
                        metro_toast("WI-FI", "turning wi-fi off...", "");
                        web_files_stop();
                        byok_wifi_deinit();
                        s_wifi_en = false;
                        byok_settings_save_wifi_enabled(false);
                    } else {
                        s_wifi_en = true;
                        byok_settings_save_wifi_enabled(true);
                        metro_toast("WI-FI", "turning wi-fi on...", "connecting saved ap");
                        byok_wifi_cred_t dummy[1];
                        if (byok_wifi_load_creds(dummy, 1) > 0 && strcmp(dummy[0].ssid, "YOUR_WIFI_SSID") != 0) {
                            byok_ble_kb_set_wifi_priority(true);
                            byok_wifi_autoconnect(6000, NULL, 0);
                            byok_ble_kb_set_wifi_priority(false);
                        } else {
                            byok_wifi_init();
                        }
                    }
                    break;
                case SET_WIFI_SETUP:
                    open_wifi_setup();
                    break;
                case SET_BT_TOGGLE:
                    if (s_bt_en) {
                        metro_toast("BLUETOOTH", "turning bluetooth off...", "");
                        byok_ble_kb_disable();
                        s_bt_en = false;
                        byok_settings_save_bt_enabled(false);
                    } else {
                        metro_toast("BLUETOOTH", "turning bluetooth on...", "reconnecting keyboard");
                        s_bt_en = true;
                        byok_settings_save_bt_enabled(true);
                        byok_ble_kb_enable(s_key_q);
                    }
                    break;
                case SET_BT_SETUP:
                    if (!s_bt_en) {
                        metro_toast("BLUETOOTH", "enabling bluetooth...", "");
                        s_bt_en = true;
                        byok_settings_save_bt_enabled(true);
                        byok_ble_kb_enable(s_key_q);
                    }
                    s_scr = SCR_BT;
                    s_bt_sel = 0;
                    s_bt_scroll = 0;
                    ui_list_anim_reset(&s_bt_anim);
                    trigger_pivot_slide(1);
                    break;
                case SET_BACKLIGHT:
                    byok_backlight_cycle();
                    byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                    break;
                case SET_CONTRAST:
                    s_contrast_orig = byok_lcd_get_contrast();
                    s_bias_orig = byok_lcd_get_bias();
                    s_contrast_ret_scr = SCR_PIVOT;
                    ui_ease_snap(&s_ct_bar_anim, (float)(((int)(s_contrast_orig - 0x10) * 100) / (0xC0 - 0x10)));
                    s_scr = SCR_CONTRAST;
                    break;
                case SET_ROM_DL:
                    metro_toast("BOOTLOADER", "rebooting to rom flash", "connect esptool now");
                    vTaskDelay(pdMS_TO_TICKS(500));
                    byok_enter_download_mode();
                    break;
            }
        }
    } else if (s_scr == SCR_WIFI) {
        if (s_ap_count == 0) {
            open_wifi_setup();
        } else if (!s_aps[s_wifi_sel].secure) {
            do_wifi_connect(s_aps[s_wifi_sel].ssid, "");
        } else {
            snprintf(s_pass_ssid, sizeof(s_pass_ssid), "%s", s_aps[s_wifi_sel].ssid);
            s_pass_buf[0] = 0;
            s_pass_len = 0;
            s_btn_char_idx = 0;
            s_scr = SCR_WIFI_PASS;
        }
    } else if (s_scr == SCR_WIFI_PASS) {
        if (long_press) {
            do_wifi_connect(s_pass_ssid, s_pass_buf);
        } else if (s_pass_len < 63) {
            s_pass_buf[s_pass_len++] = BTN_CHARSET[s_btn_char_idx];
            s_pass_buf[s_pass_len] = 0;
        }
    } else if (s_scr == SCR_BT) {
        if (s_bt_sel == 0) {
            metro_toast("BLUETOOTH", "scanning 5 seconds...", "put keyboard in pairing mode");
            byok_led_set(BYOK_LED_BLINK, 0, 10, 40);
            s_bt_count = byok_ble_kb_scan(5);
            byok_led_set(BYOK_LED_BREATHE, 20, 12, 0);
            if (s_bt_count > 0) s_bt_sel = 2;
        } else if (s_bt_sel == 1) {
            byok_ble_kb_forget_saved();
            metro_toast("BLUETOOTH", "saved keyboard cleared", "");
            vTaskDelay(pdMS_TO_TICKS(800));
        } else {
            int dev_i = s_bt_sel - 2;
            metro_toast("PAIRING", byok_ble_kb_scan_name(dev_i), "connecting and bonding...");
            byok_ble_kb_connect_index(dev_i);
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
    } else if (s_scr == SCR_CONTRAST) {
        byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        byok_settings_save_bias(byok_lcd_get_bias());
        byok_led_flash(0, 40, 0, 400);
        s_scr = s_contrast_ret_scr;
    } else if (s_scr == SCR_SYSINFO) {
        s_scr = SCR_PIVOT;
    } else if (s_scr == SCR_DISK) {
        esp_restart();
    }
}

static void handle_power_or_back(void) {
    if (s_scr == SCR_PIVOT) {
        metro_pivot_t next = (metro_pivot_t)((s_pivot + 1) % PIVOT_COUNT);
        if (next == PIVOT_APPS) refresh_apps();
        switch_pivot(next, 1);
    } else if (s_scr == SCR_DISK) {
        esp_restart();
    } else if (s_scr == SCR_CONTRAST) {
        byok_lcd_set_contrast(s_contrast_orig);
        byok_lcd_set_bias(s_bias_orig);
        s_scr = s_contrast_ret_scr;
    } else if (s_scr == SCR_WIFI_PASS) {
        s_scr = SCR_WIFI;
    } else if (s_scr == SCR_WIFI || s_scr == SCR_BT) {
        switch_pivot(PIVOT_SYSTEM, -1);
    } else {
        s_scr = SCR_PIVOT;
        trigger_pivot_slide(-1);
    }
}

// ---------- Boot Background Init ----------

static volatile bool s_boot_sd_done = false;
static volatile bool s_boot_net_dirty = false;

static void boot_bg_init_task(void *arg) {
    (void)arg;
    byok_sd_mount();
    if (byok_sd_is_mounted()) {
        unlink("/sdcard/apps/02_Retro_Arcade.bin");
        unlink("/sdcard/apps/02_Retro_Arcade.json");
    }
    byok_sd_ensure_dirs();
    refresh_apps();
    s_boot_sd_done = true;

    bool ble_ok = s_bt_en && (byok_ble_kb_init(s_key_q) == ESP_OK);

    if (s_wifi_en) {
        byok_wifi_cred_t dummy[1];
        if (byok_wifi_load_creds(dummy, 1) > 0 && strcmp(dummy[0].ssid, "YOUR_WIFI_SSID") != 0) {
            byok_wifi_autoconnect(6000, NULL, 0);
            s_boot_net_dirty = true;
        }
    }

    if (ble_ok && s_bt_en) {
        byok_ble_kb_autoreconnect();
    }
    s_boot_net_dirty = true;
    vTaskDelete(NULL);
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
    s_wifi_en   = byok_settings_load_wifi_enabled();
    s_bt_en     = byok_settings_load_bt_enabled();
    s_dark_mode = byok_settings_load_dark_mode();
    byok_backlight_set(bl);

    byok_led_init();
    byok_led_set(BYOK_LED_BREATHE, 20, 12, 0);
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(s_dark_mode);
    byok_buttons_init();

    s_key_q = xQueueCreate(32, sizeof(byok_key_t));
    byok_usb_serial_input_start(s_key_q);
    xTaskCreatePinnedToCore(boot_bg_init_task, "boot_init", 6144, NULL, 4, NULL, 0);

    play_dino_boot_animation();

    while (!s_boot_sd_done) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    update_battery_cache(true);
    ESP_LOGI(TAG, "Metro UI ready (%s theme, %d apps)", s_dark_mode ? "dark" : "light", s_app_count);
    switch_pivot(PIVOT_APPS, 1);
    sync_screen_targets();
    render_current();

    int64_t last_refresh_ms = esp_timer_get_time() / 1000LL;
    int64_t last_frame_us = esp_timer_get_time();
    bool anim_active = true;

    for (;;) {
        bool dirty = false;
        if (s_boot_net_dirty) {
            s_boot_net_dirty = false;
            dirty = true;
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                if (s_scr == SCR_FILES) file_mgr_close();
                refresh_apps();
                switch_pivot(PIVOT_APPS, -1);
                dirty = true;
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                web_files_stop();
                byok_power_off();
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_LONG) {
                if (s_scr != SCR_DISK && s_scr != SCR_CONTRAST) {
                    if (s_scr == SCR_FILES) file_mgr_close();
                    s_contrast_ret_scr = (s_scr == SCR_FILES) ? SCR_PIVOT : s_scr;
                    s_contrast_orig = byok_lcd_get_contrast();
                    s_bias_orig = byok_lcd_get_bias();
                    ui_ease_snap(&s_ct_bar_anim, (float)(((int)(s_contrast_orig - 0x10) * 100) / (0xC0 - 0x10)));
                    s_scr = SCR_CONTRAST;
                    dirty = true;
                }
            } else if (s_scr == SCR_FILES) {
                if (!file_mgr_handle_btn(&bev)) {
                    file_mgr_close();
                    refresh_apps();
                    s_scr = SCR_PIVOT;
                    trigger_pivot_slide(-1);
                }
                dirty = true;
            } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                handle_action_up();
                dirty = true;
            } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                handle_action_down();
                dirty = true;
            } else if (bev.id == BYOK_BTN_EXECUTE && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_LONG)) {
                handle_action_exec(bev.kind == BYOK_BTN_EVT_LONG);
                dirty = true;
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                if (s_scr == SCR_CONTRAST) {
                    static const uint8_t order[4] = {1, 2, 3, 0};
                    uint8_t cur = byok_lcd_get_bias();
                    uint8_t next = 1;
                    for (int k = 0; k < 4; k++) {
                        if (order[k] == cur) { next = order[(k + 1) & 3]; break; }
                    }
                    byok_lcd_set_bias(next);
                } else if (s_scr == SCR_WIFI) {
                    open_wifi_setup();
                } else if (s_scr == SCR_WIFI_PASS) {
                    if (s_pass_len > 0) s_pass_buf[--s_pass_len] = 0;
                } else {
                    byok_backlight_cycle();
                    byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                }
                dirty = true;
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                handle_power_or_back();
                dirty = true;
            }
        }

        byok_key_t kev;
        while (xQueueReceive(s_key_q, &kev, 0) == pdTRUE) {
            if (kev.kind == BYOK_KEY_EVT_BT_CONNECTED) {
                byok_led_flash(0, 40, 20, 600);
                dirty = true;
            } else if (kev.kind == BYOK_KEY_EVT_BT_DISCONNECTED) {
                dirty = true;
            } else if (s_scr == SCR_FILES) {
                if (!file_mgr_handle_key(&kev)) {
                    file_mgr_close();
                    refresh_apps();
                    s_scr = SCR_PIVOT;
                    trigger_pivot_slide(-1);
                }
                dirty = true;
            } else if (s_scr == SCR_WIFI_PASS) {
                if (kev.kind == BYOK_KEY_ENTER) {
                    do_wifi_connect(s_pass_ssid, s_pass_buf);
                    dirty = true;
                } else if (kev.kind == BYOK_KEY_ESC) {
                    s_scr = SCR_WIFI;
                    dirty = true;
                } else if (kev.kind == BYOK_KEY_BKSP) {
                    if (s_pass_len > 0) s_pass_buf[--s_pass_len] = 0;
                    dirty = true;
                } else if (kev.kind == BYOK_KEY_CHAR && !kev.ctrl && kev.ch >= 32 && kev.ch <= 126 && s_pass_len < 63) {
                    s_pass_buf[s_pass_len++] = kev.ch;
                    s_pass_buf[s_pass_len] = 0;
                    dirty = true;
                }
            } else {
                if (kev.kind == BYOK_KEY_UP) { handle_action_up(); dirty = true; }
                else if (kev.kind == BYOK_KEY_DOWN) { handle_action_down(); dirty = true; }
                else if (kev.kind == BYOK_KEY_ENTER) { handle_action_exec(false); dirty = true; }
                else if (kev.kind == BYOK_KEY_RIGHT || kev.kind == BYOK_KEY_TAB) {
                    if (s_scr == SCR_PIVOT) {
                        metro_pivot_t nxt = (metro_pivot_t)((s_pivot + 1) % PIVOT_COUNT);
                        if (nxt == PIVOT_APPS) refresh_apps();
                        switch_pivot(nxt, 1);
                        dirty = true;
                    }
                } else if (kev.kind == BYOK_KEY_LEFT) {
                    if (s_scr == SCR_PIVOT) {
                        metro_pivot_t prv = (metro_pivot_t)((s_pivot + PIVOT_COUNT - 1) % PIVOT_COUNT);
                        if (prv == PIVOT_APPS) refresh_apps();
                        switch_pivot(prv, -1);
                        dirty = true;
                    }
                } else if (kev.kind == BYOK_KEY_ESC) {
                    handle_power_or_back();
                    dirty = true;
                }
            }
        }

        int64_t now_us = esp_timer_get_time();
        int64_t now_ms = now_us / 1000LL;
        int64_t interval = (s_scr == SCR_FILES && web_files_is_running()) ? 1500 : 5000;

        if (dirty) {
            float dt = (float)(now_us - last_frame_us) / 1000000.0f;
            if (dt > 0.030f || dt < 0.008f) dt = 0.022f;
            anim_active = step_active_anim(dt);
            last_frame_us = now_us;
            last_refresh_ms = now_ms;
            render_current();
        } else if (anim_active) {
            float dt = (float)(now_us - last_frame_us) / 1000000.0f;
            last_frame_us = now_us;
            anim_active = step_active_anim(dt);
            last_refresh_ms = now_ms;
            render_current();
        } else if ((now_ms - last_refresh_ms) >= interval) {
            last_refresh_ms = now_ms;
            last_frame_us = now_us;
            render_current();
        }

        if (anim_active) {
            int64_t spent_ms = (esp_timer_get_time() - now_us) / 1000LL;
            int wait_ms = 24 - (int)spent_ms;
            if (wait_ms < 2) wait_ms = 2;
            vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}
