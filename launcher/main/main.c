// TomatOS Paper Edition — Windows Phone 7 Metro Launcher for M5Stack PaperMono-Lite (480x800 E-Ink)
// Flashed into `factory` (0x10000). Launches any ESP32-S3 .bin from /sdcard/apps/ into `ota_0` (4 MB).
// Hold KEY1 (GPIO 2) for 2s at boot from ANY app to return here immediately!
//
// Controls (Touch-First + Side Keys + BLE/USB Keyboard):
//  - Touch: Tap Pivot tabs (`apps` / `tools` / `system`) or swipe left/right to switch tabs;
//           tap any row to open/launch/toggle; long-press an app to force-reflash;
//           bottom quick dock: LIGHT | REFRESH | FILES | DISK.
//  - Side Keys: KEY1 short = UP, KEY2 short = DOWN, KEY1 long = EXECUTE, KEY2 long = Back/Next Tab,
//               KEY1 + KEY2 hold = Return to Apps Pivot & Full Refresh.

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "byok_bsp.h"
#include "metro_ui.h"
#include "touch_kbd.h"
#include "file_mgr.h"
#include "web_files.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define MAX_SD_APPS      32
#define LIST_Y0          104
#define APPS_ROW_H       78
#define APPS_VIS_ROWS    8
#define TOOLS_ROW_H      96
#define SYS_ROW_H        78
#define WIFI_ROW_H       78
#define WIFI_VIS_ROWS    8

static const char *TAG = "tomatos_paper";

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
    SCR_DISK,
    SCR_SYSINFO,
} screen_t;

typedef enum {
    TOOL_FILES = 0,
    TOOL_DISK,
    TOOL_FULL_REFRESH,
    TOOL_ABOUT,
    TOOL_RESCAN,
    TOOL_POWEROFF,
    TOOL_COUNT,
} tool_item_t;

typedef enum {
    SET_THEME = 0,
    SET_FRONTLIGHT,
    SET_EPD_MODE,
    SET_WIFI_TOGGLE,
    SET_WIFI_SETUP,
    SET_BT_TOGGLE,
    SET_BT_SETUP,
    SET_ROM_DL,
    SET_COUNT,
} settings_item_t;

static QueueHandle_t    s_key_q = NULL;
static byok_app_entry_t s_apps[MAX_SD_APPS];
static int              s_app_count = 0;

static screen_t         s_scr   = SCR_PIVOT;
static metro_pivot_t    s_pivot = PIVOT_APPS;
static int              s_tab_x0[PIVOT_COUNT] = {12, 130, 250};
static int              s_tab_x1[PIVOT_COUNT] = {120, 240, 420};

static int s_app_sel     = 0;
static int s_app_scroll  = 0;
static int s_tool_sel    = 0;
static int s_set_sel     = 0;

// Wi-Fi scan & Touch QWERTY password state
static byok_wifi_ap_t s_aps[16];
static int            s_ap_count = 0;
static int            s_wifi_sel = 0;
static int            s_wifi_scroll = 0;
static char           s_pass_ssid[33] = "";
static char           s_pass_buf[65] = "";
static int            s_pass_len = 0;
static tkbd_layer_t   s_pass_kbd_layer = TKBD_LOWER;

// BT scan state
static int s_bt_count = 0;
static int s_bt_sel = 0;

// System settings state
static bool s_dark_mode = false;
static bool s_wifi_en   = true;
static bool s_bt_en     = true;

// Cached telemetry (only triggers E-Ink redraw when visible status changes!)
static int                 s_batt_pct = -1;
static byok_charge_state_t s_chg = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

// Progress throttle for E-Ink OTA flashing (avoids 100 slow refreshes!)
static int  s_last_flash_pct = -100;
static char s_last_flash_stage[32] = "";

static void update_battery_cache(bool force) {
    int64_t now = esp_timer_get_time() / 1000LL;
    if (!force && (now - s_last_batt_ms) < 15000) return;
    s_last_batt_ms = now;
    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
}

static void clamp_app_scroll(void) {
    if (s_app_count <= 0) { s_app_sel = s_app_scroll = 0; return; }
    if (s_app_sel < 0) s_app_sel = 0;
    if (s_app_sel >= s_app_count) s_app_sel = s_app_count - 1;
    if (s_app_sel < s_app_scroll) s_app_scroll = s_app_sel;
    if (s_app_sel >= s_app_scroll + APPS_VIS_ROWS) s_app_scroll = s_app_sel - APPS_VIS_ROWS + 1;
    int max_sc = s_app_count - APPS_VIS_ROWS;
    if (max_sc < 0) max_sc = 0;
    if (s_app_scroll > max_sc) s_app_scroll = max_sc;
    if (s_app_scroll < 0) s_app_scroll = 0;
}

static void clamp_wifi_scroll(void) {
    if (s_ap_count <= 0) { s_wifi_sel = s_wifi_scroll = 0; return; }
    if (s_wifi_sel < 0) s_wifi_sel = 0;
    if (s_wifi_sel >= s_ap_count) s_wifi_sel = s_ap_count - 1;
    if (s_wifi_sel < s_wifi_scroll) s_wifi_scroll = s_wifi_sel;
    if (s_wifi_sel >= s_wifi_scroll + WIFI_VIS_ROWS) s_wifi_scroll = s_wifi_sel - WIFI_VIS_ROWS + 1;
    int max_sc = s_ap_count - WIFI_VIS_ROWS;
    if (max_sc < 0) max_sc = 0;
    if (s_wifi_scroll > max_sc) s_wifi_scroll = max_sc;
    if (s_wifi_scroll < 0) s_wifi_scroll = 0;
}

static void refresh_apps(void) {
    if (!byok_sd_is_mounted()) byok_sd_mount();
    if (byok_sd_is_mounted()) {
        byok_sd_ensure_dirs();
        s_app_count = byok_ota_scan_apps(s_apps, MAX_SD_APPS);
    } else {
        s_app_count = 0;
    }
    clamp_app_scroll();
}

static void tool_item_info(int idx, const char **title, const char **sub, char *badge, size_t b_sz) {
    *title = "";
    *sub = "";
    badge[0] = '\0';
    switch (idx) {
        case TOOL_FILES:
            *title = "files";
            *sub = "sd browser, text editor & wi-fi webdav share";
            if (web_files_is_running()) snprintf(badge, b_sz, "WEB");
            break;
        case TOOL_DISK:
            *title = "disk mode";
            *sub = "mount microsd card directly over usb-c";
            break;
        case TOOL_FULL_REFRESH:
            *title = "full refresh";
            *sub = "run clean e-ink flash to remove ghosting";
            break;
        case TOOL_ABOUT:
            *title = "about";
            *sub = "paperlite hardware, battery, ip & storage";
            break;
        case TOOL_RESCAN:
            *title = "refresh apps";
            *sub = "rescan /sdcard/apps/*.bin";
            break;
        case TOOL_POWEROFF:
            *title = "power off";
            *sub = "clean e-ink sleep wallpaper & pm1 shutdown";
            break;
    }
}

static void settings_item_info(int idx, const char **title, char *sub, size_t sub_sz, char *badge, size_t b_sz) {
    *title = "";
    sub[0] = '\0';
    badge[0] = '\0';
    switch (idx) {
        case SET_THEME:
            *title = "theme";
            snprintf(sub, sub_sz, "%s", s_dark_mode ? "inverted dark e-ink" : "classic white paper");
            snprintf(badge, b_sz, "%s", s_dark_mode ? "DARK" : "LIGHT");
            break;
        case SET_FRONTLIGHT:
            *title = "frontlight";
            snprintf(sub, sub_sz, "tap to step warm frontlight brightness");
            snprintf(badge, b_sz, "%d%%", byok_backlight_get());
            break;
        case SET_EPD_MODE: {
            uint8_t b = byok_lcd_get_bias();
            *title = "epd refresh";
            snprintf(sub, sub_sz, "auto full-clean cadence between partials");
            snprintf(badge, b_sz, "%s", byok_lcd_bias_str(b));
            break;
        }
        case SET_WIFI_TOGGLE: {
            *title = "wi-fi";
            char ssid[33] = "";
            if (s_wifi_en && byok_wifi_is_connected() && byok_wifi_get_ssid(ssid, sizeof(ssid))) {
                snprintf(sub, sub_sz, "connected: %.26s", ssid);
            } else {
                snprintf(sub, sub_sz, "%s", s_wifi_en ? "enabled (idle)" : "radio off");
            }
            snprintf(badge, b_sz, "%s", s_wifi_en ? "ON" : "OFF");
            break;
        }
        case SET_WIFI_SETUP: {
            *title = "wi-fi setup";
            char ip[20] = "";
            if (s_wifi_en && byok_wifi_is_connected() && byok_wifi_get_ip(ip, sizeof(ip))) {
                snprintf(sub, sub_sz, "ip %s · tap to scan", ip);
            } else {
                snprintf(sub, sub_sz, "scan 2.4ghz networks & join");
            }
            break;
        }
        case SET_BT_TOGGLE:
            *title = "bluetooth";
            if (s_bt_en && byok_ble_kb_is_connected()) {
                snprintf(sub, sub_sz, "connected: %.24s", byok_ble_kb_connected_name());
            } else {
                snprintf(sub, sub_sz, "%s", s_bt_en ? "enabled (hid keyboard)" : "radio off");
            }
            snprintf(badge, b_sz, "%s", s_bt_en ? "ON" : "OFF");
            break;
        case SET_BT_SETUP:
            *title = "bt keyboard";
            snprintf(sub, sub_sz, "%s", byok_ble_kb_is_connected() ? "paired · tap to manage" : "scan, pair or forget keyboard");
            break;
        case SET_ROM_DL:
            *title = "rom flash";
            snprintf(sub, sub_sz, "reboot into esp32-s3 usb download mode");
            break;
    }
}

// ============================================================================
// Renderers (480x800 Crisp E-Ink)
// ============================================================================
static void render_boot_splash(void) {
    byok_gfx_clear(true);
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int cy = sh / 2 - 48;

    const char *title = "tomatos";
    int tw = metro_pivot_width(title);
    metro_pivot_str_clip((sw - tw) / 2, cy, title, 0, 0, sw, sh, false);
    byok_gfx_fill_rect((sw - tw) / 2, cy + 44, tw, 4, true);

    const char *sub = "paper edition  v" BYOK_OS_VERSION;
    int sw2 = metro_sub_width(sub);
    metro_sub_str_clip((sw - sw2) / 2, cy + 62, sub, 0, 0, sw, sh, false);

    const char *hint = "MOUNTING MICROSD...";
    int hw = byok_gfx_ui_width_s(hint, 2);
    byok_gfx_str_ui_s((sw - hw) / 2, sh - 110, hint, 2, false);

    m5p_lcd_flush_full();
}

static void flash_progress_cb(int pct, uint32_t written, uint32_t total, const char *stage) {
    const char *st = stage ? stage : "flashing...";
    bool stage_changed = (strncmp(s_last_flash_stage, st, sizeof(s_last_flash_stage) - 1) != 0);
    // Throttle E-Ink updates to ~25% steps or stage changes so OTA stays blazing fast!
    if (!stage_changed && pct > 0 && pct < 100 && (pct - s_last_flash_pct) < 25) {
        return;
    }
    s_last_flash_pct = pct;
    snprintf(s_last_flash_stage, sizeof(s_last_flash_stage), "%.31s", st);

    byok_gfx_clear(true);
    metro_draw_sub_header("loading", "ota0",
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    metro_item_str_clip(24, 180, st, 20, 160, BYOK_LCD_W - 20, 230, true, false);
    byok_gfx_round_rect(24, 240, BYOK_LCD_W - 48, 32, 6, true);
    int fw = ((BYOK_LCD_W - 56) * pct) / 100;
    if (fw > 0) byok_gfx_fill_round_rect(28, 244, fw, 24, 4, true);

    char info[64];
    snprintf(info, sizeof(info), "%d%%   %lu / %lu kb",
             pct, (unsigned long)(written / 1024), (unsigned long)(total / 1024));
    metro_sub_str_clip(24, 294, info, 20, 286, BYOK_LCD_W - 20, 330, false);

    byok_gfx_round_rect(24, 420, BYOK_LCD_W - 48, 96, 8, true);
    byok_gfx_str_ui_s(42, 444, "EMERGENCY RETURN TO TOMATOS", 2, false);
    metro_sub_str_clip(42, 474, "hold side key1 (top) for 2s during boot",
                       36, 466, BYOK_LCD_W - 36, 510, false);
    byok_lcd_flush();

    uint8_t g = (uint8_t)((pct * 36) / 100);
    uint8_t b = (uint8_t)(((100 - pct) * 36) / 100);
    byok_led_set(BYOK_LED_SOLID, 0, g, b);
}

static void render_pivot_apps(void) {
    if (!byok_sd_is_mounted()) {
        byok_gfx_round_rect(24, 140, BYOK_LCD_W - 48, 230, 8, true);
        metro_item_str_clip(44, 174, "no microsd card", 40, 160, BYOK_LCD_W - 40, 214, true, false);
        metro_sub_str_clip(44, 224, "insert a fat32 microsd card into the bottom slot",
                           40, 216, BYOK_LCD_W - 40, 256, false);
        metro_sub_str_clip(44, 260, "then tap tools -> refresh apps.",
                           40, 252, BYOK_LCD_W - 40, 296, false);
        return;
    }
    if (s_app_count == 0) {
        byok_gfx_round_rect(24, 140, BYOK_LCD_W - 48, 250, 8, true);
        metro_item_str_clip(44, 174, "no apps found", 40, 160, BYOK_LCD_W - 40, 214, true, false);
        metro_sub_str_clip(44, 224, "copy esp32-s3 .bin apps into /apps/ via:",
                           40, 216, BYOK_LCD_W - 40, 256, false);
        metro_sub_str_clip(44, 264, "1. tap DISK below for usb-c storage",
                           40, 256, BYOK_LCD_W - 40, 296, false);
        metro_sub_str_clip(44, 298, "2. tap FILES -> wi-fi share (web/webdav)",
                           40, 290, BYOK_LCD_W - 40, 330, false);
        return;
    }

    clamp_app_scroll();
    for (int r = 0; r < APPS_VIS_ROWS; r++) {
        int i = s_app_scroll + r;
        if (i >= s_app_count) break;
        const byok_app_entry_t *a = &s_apps[i];
        int y = LIST_Y0 + r * APPS_ROW_H;

        char low_name[48], sub[72], badge[16] = "";
        metro_to_lower(a->name, low_name, sizeof(low_name));
        if (!a->valid_esp32s3) {
            snprintf(badge, sizeof(badge), "BAD");
            snprintf(sub, sizeof(sub), "invalid esp32-s3 firmware header");
        } else if (a->is_cached_in_ota0) {
            snprintf(badge, sizeof(badge), "FAST");
            snprintf(sub, sizeof(sub), "cached in ota0 · instant boot (%lu kb)",
                     (unsigned long)(a->size_bytes / 1024));
        } else {
            snprintf(badge, sizeof(badge), "%luK", (unsigned long)(a->size_bytes / 1024));
            if (a->desc[0]) snprintf(sub, sizeof(sub), "%.52s", a->desc);
            else snprintf(sub, sizeof(sub), "tap to launch · hold to force reflash");
        }
        metro_draw_row(y, APPS_ROW_H, low_name, sub, badge, (i == s_app_sel));
    }

    metro_scrollbar(BYOK_LCD_W - 10, LIST_Y0 + 4, APPS_VIS_ROWS * APPS_ROW_H - 8,
                    s_app_count, APPS_VIS_ROWS, s_app_scroll);
}

static void render_pivot_tools(void) {
    for (int i = 0; i < TOOL_COUNT; i++) {
        const char *title = "", *sub = "";
        char badge[16] = "";
        tool_item_info(i, &title, &sub, badge, sizeof(badge));
        metro_draw_row(LIST_Y0 + i * TOOLS_ROW_H, TOOLS_ROW_H, title, sub, badge, (i == s_tool_sel));
    }
}

static void render_pivot_system(void) {
    for (int i = 0; i < SET_COUNT; i++) {
        const char *title = "";
        char sub[64], badge[16];
        settings_item_info(i, &title, sub, sizeof(sub), badge, sizeof(badge));
        metro_draw_row(LIST_Y0 + i * SYS_ROW_H, SYS_ROW_H, title, sub, badge, (i == s_set_sel));
    }
}

static void render_pivot_screen(void) {
    byok_gfx_clear(true);
    metro_draw_pivot_header(PIVOT_TABS, PIVOT_COUNT, (int)s_pivot,
                            s_tab_x0, s_tab_x1,
                            byok_wifi_is_connected(),
                            byok_ble_kb_is_connected(),
                            s_batt_pct,
                            s_chg == BYOK_CHG_CHARGING);

    switch (s_pivot) {
        case PIVOT_APPS:   render_pivot_apps(); break;
        case PIVOT_TOOLS:  render_pivot_tools(); break;
        case PIVOT_SYSTEM: render_pivot_system(); break;
        default: break;
    }

    char light_lbl[16];
    snprintf(light_lbl, sizeof(light_lbl), "LIGHT %d%%", byok_backlight_get());
    metro_draw_bottom_bar(light_lbl, "REFRESH", "FILES", "DISK");
    byok_lcd_flush();
}

static void render_wifi(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("wi-fi", "networks",
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    if (s_ap_count == 0) {
        metro_item_str_clip(24, 150, "no networks found", 20, 140, BYOK_LCD_W - 20, 194, true, false);
        metro_sub_str_clip(24, 198, "tap rescan below to search 2.4ghz access points",
                           20, 190, BYOK_LCD_W - 20, 232, false);
    } else {
        clamp_wifi_scroll();
        for (int r = 0; r < WIFI_VIS_ROWS; r++) {
            int i = s_wifi_scroll + r;
            if (i >= s_ap_count) break;
            char sub[40], badge[16];
            snprintf(sub, sizeof(sub), "%s", s_aps[i].secure ? "wpa2 / secured" : "open network");
            snprintf(badge, sizeof(badge), "%ddB", s_aps[i].rssi);
            metro_draw_row(LIST_Y0 + r * WIFI_ROW_H, WIFI_ROW_H, s_aps[i].ssid, sub, badge, (i == s_wifi_sel));
        }
        metro_scrollbar(BYOK_LCD_W - 10, LIST_Y0 + 4, WIFI_VIS_ROWS * WIFI_ROW_H - 8,
                        s_ap_count, WIFI_VIS_ROWS, s_wifi_scroll);
    }
    metro_draw_bottom_bar("BACK", "RESCAN", "PREV", "NEXT");
    byok_lcd_flush();
}

static void render_wifi_pass(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("password", NULL,
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    char lbl[64];
    snprintf(lbl, sizeof(lbl), "network: %.32s", s_pass_ssid);
    metro_item_str_clip(24, 114, lbl, 20, 106, BYOK_LCD_W - 20, 154, false, false);

    byok_gfx_round_rect(24, 164, BYOK_LCD_W - 48, 62, 6, true);
    int vis_start = (s_pass_len > 28) ? (s_pass_len - 28) : 0;
    byok_gfx_str7x12_s_max(38, 184, s_pass_buf + vis_start, BYOK_LCD_W - 56, 2, false);
    int cur_x = 38 + (s_pass_len - vis_start) * 14;
    if (cur_x < BYOK_LCD_W - 44) byok_gfx_fill_rect(cur_x + 2, 182, 4, 28, true);

    char len_hint[64];
    snprintf(len_hint, sizeof(len_hint), "%d chars · tap touch keys or use ble/usb keyboard", s_pass_len);
    metro_sub_str_clip(24, 246, len_hint, 20, 238, BYOK_LCD_W - 20, 276, false);

    touch_kbd_draw(s_pass_kbd_layer, "JOIN");
    metro_draw_bottom_bar("CANCEL", "CLEAR", "REFRESH", "JOIN");
    byok_lcd_flush();
}

static void render_bt(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("bluetooth", "keyboards",
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    int total = 2 + s_bt_count;
    if (total > 8) total = 8;
    for (int i = 0; i < total; i++) {
        char title[48], sub[64];
        if (i == 0) {
            snprintf(title, sizeof(title), "scan keyboards");
            snprintf(sub, sizeof(sub), "put ble keyboard into pairing mode (5s)");
        } else if (i == 1) {
            snprintf(title, sizeof(title), "forget saved keyboard");
            if (byok_ble_kb_is_connected()) {
                snprintf(sub, sizeof(sub), "active: %.32s", byok_ble_kb_connected_name());
            } else {
                char saved[40] = "";
                if (byok_ble_kb_has_saved(saved, sizeof(saved))) {
                    snprintf(sub, sizeof(sub), "saved: %.32s", saved);
                } else {
                    snprintf(sub, sizeof(sub), "no bonded keyboard");
                }
            }
        } else {
            metro_to_lower(byok_ble_kb_scan_name(i - 2), title, sizeof(title));
            snprintf(sub, sizeof(sub), "tap to pair and bond");
        }
        metro_draw_row(LIST_Y0 + i * 78, 78, title, sub, NULL, (i == s_bt_sel));
    }
    metro_draw_bottom_bar("BACK", "SCAN 5S", "REFRESH", NULL);
    byok_lcd_flush();
}

static void render_sysinfo(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("about", "paperlite",
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int vbat = byok_power_battery_mv();
    int vin  = m5p_pm1_read_vin_mv();

    char ip[24] = "offline", ssid[36] = "none";
    byok_wifi_get_ip(ip, sizeof(ip));
    byok_wifi_get_ssid(ssid, sizeof(ssid));

    uint32_t tot_mb = 0, free_mb = 0;
    bool has_sd = byok_sd_space_mb(&tot_mb, &free_mb);
    size_t free_dram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;

    char r1[72], r2[72], r3[72], r4[72], r5[72], r6[72];
    snprintf(r1, sizeof(r1), "tomatos v%s  ·  esp32-s3r8 (240 mhz)", BYOK_OS_VERSION);
    snprintf(r2, sizeof(r2), "16mb flash  ·  free psram %u kb  ·  dram %u kb",
             (unsigned)free_psram, (unsigned)free_dram);
    snprintf(r3, sizeof(r3), "vbat %d mv (%d%%)  ·  vin %d mv  ·  %s",
             vbat, s_batt_pct, vin,
             s_chg == BYOK_CHG_FULL ? "full" : (s_chg == BYOK_CHG_CHARGING ? "charging" : "battery"));
    snprintf(r4, sizeof(r4), "mac %02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(r5, sizeof(r5), "ssid %.20s  ·  ip %s", ssid, ip);
    if (has_sd) {
        snprintf(r6, sizeof(r6), "microsd %lu / %lu mb free  ·  %d apps",
                 (unsigned long)free_mb, (unsigned long)tot_mb, s_app_count);
    } else {
        snprintf(r6, sizeof(r6), "microsd not mounted");
    }

    metro_draw_row(110, 76, "firmware", r1, NULL, false);
    metro_draw_row(186, 76, "memory",   r2, NULL, false);
    metro_draw_row(262, 76, "power",    r3, NULL, false);
    metro_draw_row(338, 76, "wi-fi",    r5, NULL, false);
    metro_draw_row(414, 76, "mac addr", r4, NULL, false);
    metro_draw_row(490, 76, "storage",  r6, NULL, false);

    byok_gfx_round_rect(24, 594, BYOK_LCD_W - 48, 108, 8, true);
    byok_gfx_str_ui_s(42, 616, "BOOTLOADER ESCAPE TIP", 2, false);
    metro_sub_str_clip(42, 648, "hold side key1 (top) for 2s at power-on",
                       36, 640, BYOK_LCD_W - 36, 680, false);
    metro_sub_str_clip(42, 672, "to return to tomatos from any sd app.",
                       36, 668, BYOK_LCD_W - 36, 698, false);

    metro_draw_bottom_bar("BACK", "FULL REFRESH", NULL, NULL);
    byok_lcd_flush();
}

static void render_disk(void) {
    byok_gfx_clear(true);
    metro_draw_sub_header("disk mode", "usb-c",
                          byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                          s_batt_pct, s_chg == BYOK_CHG_CHARGING);

    byok_gfx_round_rect(24, 146, BYOK_LCD_W - 48, 286, 8, true);
    metro_item_str_clip(44, 178, "usb-c mass storage active", 40, 166, BYOK_LCD_W - 40, 218, true, false);
    metro_sub_str_clip(44, 232, "your microsd card is mounted on the computer.",
                       40, 224, BYOK_LCD_W - 40, 264, false);
    metro_sub_str_clip(44, 274, "· drop esp32-s3 .bin apps into /apps/",
                       40, 266, BYOK_LCD_W - 40, 306, false);
    metro_sub_str_clip(44, 308, "· drop .epub / .txt books into /books/",
                       40, 300, BYOK_LCD_W - 40, 340, false);
    metro_sub_str_clip(44, 356, "eject the drive safely before tapping reboot.",
                       40, 348, BYOK_LCD_W - 40, 390, false);

    byok_gfx_fill_round_rect(70, 500, BYOK_LCD_W - 140, 74, 8, true);
    const char *btn = "EXIT & REBOOT";
    int bw = byok_gfx_ui_width_s(btn, 2);
    byok_gfx_str_ui_s((BYOK_LCD_W - bw) / 2, 531, btn, 2, true);

    metro_draw_bottom_bar("REFRESH", "EXIT & REBOOT", NULL, NULL);
    m5p_lcd_flush_full();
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
        case SCR_SYSINFO:   render_sysinfo(); break;
        case SCR_DISK:      render_disk(); break;
    }
}

// ============================================================================
// Actions
// ============================================================================
static void do_wifi_connect(const char *ssid, const char *pass) {
    metro_toast("WI-FI", "Connecting...", ssid);
    byok_led_set(BYOK_LED_BLINK, 0, 20, 40);
    byok_ble_kb_set_wifi_priority(true);
    esp_err_t e = byok_wifi_connect(ssid, pass, 12000);
    byok_ble_kb_set_wifi_priority(false);
    if (e == ESP_OK) {
        byok_wifi_save_cred(ssid, pass);
        char ip[24] = "";
        byok_wifi_get_ip(ip, sizeof(ip));
        byok_led_flash(0, 40, 0, 900);
        metro_toast("WI-FI CONNECTED", ip, "Saved for all SD apps");
        vTaskDelay(pdMS_TO_TICKS(1400));
        s_pivot = PIVOT_SYSTEM;
        s_scr = SCR_PIVOT;
    } else {
        byok_led_flash(40, 0, 0, 900);
        metro_toast("WI-FI FAILED", "Check password / 2.4GHz", "");
        vTaskDelay(pdMS_TO_TICKS(1500));
        s_scr = SCR_WIFI;
    }
    byok_led_set(BYOK_LED_OFF, 0, 0, 0);
}

static void launch_app_index(int idx, bool force_reflash) {
    if (idx < 0 || idx >= s_app_count) return;
    web_files_stop();
    s_last_flash_pct = -100;
    s_last_flash_stage[0] = 0;
    char err[64] = "";
    esp_err_t e = byok_ota_launch_app(&s_apps[idx], force_reflash, flash_progress_cb, err, sizeof(err));
    if (e != ESP_OK) {
        byok_led_flash(45, 0, 0, 1200);
        metro_toast("LAUNCH ERROR", err, "Tap screen to continue");
        vTaskDelay(pdMS_TO_TICKS(1800));
        byok_led_set(BYOK_LED_OFF, 0, 0, 0);
    }
}

static void open_wifi_setup(void) {
    if (!s_wifi_en) {
        s_wifi_en = true;
        byok_settings_save_wifi_enabled(true);
    }
    s_scr = SCR_WIFI;
    metro_toast("WI-FI", "Scanning 2.4GHz networks...", "");
    byok_ble_kb_set_wifi_priority(true);
    s_ap_count = byok_wifi_scan(s_aps, 16);
    byok_ble_kb_set_wifi_priority(false);
    s_wifi_sel = 0;
    s_wifi_scroll = 0;
}

static void enter_disk_mode(void) {
    web_files_stop();
    metro_toast("USB DISK MODE", "Switching USB-C to storage...", "Wait 1s");
    if (byok_sd_enter_disk_mode() == ESP_OK) {
        byok_led_set(BYOK_LED_SOLID, 0, 20, 24);
        s_scr = SCR_DISK;
    } else {
        metro_toast("DISK ERROR", "No MicroSD card detected", "Insert FAT32 card & retry");
        vTaskDelay(pdMS_TO_TICKS(1600));
    }
}

static void exec_tool_index(int idx) {
    switch (idx) {
        case TOOL_FILES:
            file_mgr_open();
            s_scr = SCR_FILES;
            break;
        case TOOL_DISK:
            enter_disk_mode();
            break;
        case TOOL_FULL_REFRESH:
            m5p_lcd_flush_full();
            break;
        case TOOL_ABOUT:
            update_battery_cache(true);
            s_scr = SCR_SYSINFO;
            break;
        case TOOL_RESCAN:
            refresh_apps();
            metro_toast("APPS", "Rescan complete", "");
            vTaskDelay(pdMS_TO_TICKS(700));
            s_pivot = PIVOT_APPS;
            break;
        case TOOL_POWEROFF:
            web_files_stop();
            byok_power_off();
            break;
    }
}

static void exec_setting_index(int idx) {
    switch (idx) {
        case SET_THEME:
            s_dark_mode = !s_dark_mode;
            byok_lcd_set_dark_mode(s_dark_mode);
            byok_settings_save_dark_mode(s_dark_mode);
            break;
        case SET_FRONTLIGHT:
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            break;
        case SET_EPD_MODE: {
            uint8_t next = (byok_lcd_get_bias() + 1) & 3;
            byok_lcd_set_bias(next);
            byok_settings_save_bias(next);
            break;
        }
        case SET_WIFI_TOGGLE:
            if (s_wifi_en) {
                metro_toast("WI-FI", "Turning Wi-Fi off...", "");
                web_files_stop();
                byok_wifi_deinit();
                s_wifi_en = false;
                byok_settings_save_wifi_enabled(false);
            } else {
                s_wifi_en = true;
                byok_settings_save_wifi_enabled(true);
                metro_toast("WI-FI", "Turning Wi-Fi on...", "Connecting saved AP");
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
                metro_toast("BLUETOOTH", "Turning Bluetooth off...", "");
                byok_ble_kb_disable();
                s_bt_en = false;
                byok_settings_save_bt_enabled(false);
            } else {
                metro_toast("BLUETOOTH", "Turning Bluetooth on...", "Reconnecting keyboard");
                s_bt_en = true;
                byok_settings_save_bt_enabled(true);
                byok_ble_kb_enable(s_key_q);
            }
            break;
        case SET_BT_SETUP:
            if (!s_bt_en) {
                metro_toast("BLUETOOTH", "Enabling Bluetooth...", "");
                s_bt_en = true;
                byok_settings_save_bt_enabled(true);
                byok_ble_kb_enable(s_key_q);
            }
            s_bt_sel = 0;
            s_scr = SCR_BT;
            break;
        case SET_ROM_DL:
            metro_toast("BOOTLOADER", "Rebooting to USB Flash", "Connect esptool now");
            vTaskDelay(pdMS_TO_TICKS(500));
            byok_enter_download_mode();
            break;
    }
}

static void exec_wifi_index(int idx) {
    if (s_ap_count == 0) {
        open_wifi_setup();
        return;
    }
    if (idx < 0 || idx >= s_ap_count) return;
    s_wifi_sel = idx;
    if (!s_aps[idx].secure) {
        do_wifi_connect(s_aps[idx].ssid, "");
    } else {
        snprintf(s_pass_ssid, sizeof(s_pass_ssid), "%s", s_aps[idx].ssid);
        s_pass_buf[0] = 0;
        s_pass_len = 0;
        s_pass_kbd_layer = TKBD_LOWER;
        s_scr = SCR_WIFI_PASS;
    }
}

static void exec_bt_index(int idx) {
    if (idx == 0) {
        metro_toast("BLUETOOTH", "Scanning 5 seconds...", "Put keyboard in pairing mode");
        byok_led_set(BYOK_LED_BLINK, 0, 10, 40);
        s_bt_count = byok_ble_kb_scan(5);
        byok_led_set(BYOK_LED_OFF, 0, 0, 0);
        if (s_bt_count > 0) s_bt_sel = 2;
    } else if (idx == 1) {
        byok_ble_kb_forget_saved();
        metro_toast("BLUETOOTH", "Saved keyboard cleared", "");
        vTaskDelay(pdMS_TO_TICKS(900));
    } else if (idx >= 2 && (idx - 2) < s_bt_count) {
        int dev_i = idx - 2;
        metro_toast("PAIRING", byok_ble_kb_scan_name(dev_i), "Connecting & bonding...");
        byok_ble_kb_connect_index(dev_i);
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
}

static void handle_action_up(void) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) {
            s_app_sel = (s_app_sel + s_app_count - 1) % s_app_count;
            clamp_app_scroll();
        } else if (s_pivot == PIVOT_TOOLS) {
            s_tool_sel = (s_tool_sel + TOOL_COUNT - 1) % TOOL_COUNT;
        } else if (s_pivot == PIVOT_SYSTEM) {
            s_set_sel = (s_set_sel + SET_COUNT - 1) % SET_COUNT;
        }
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + s_ap_count - 1) % s_ap_count;
        clamp_wifi_scroll();
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + total - 1) % total;
    }
}

static void handle_action_down(void) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS && s_app_count > 0) {
            s_app_sel = (s_app_sel + 1) % s_app_count;
            clamp_app_scroll();
        } else if (s_pivot == PIVOT_TOOLS) {
            s_tool_sel = (s_tool_sel + 1) % TOOL_COUNT;
        } else if (s_pivot == PIVOT_SYSTEM) {
            s_set_sel = (s_set_sel + 1) % SET_COUNT;
        }
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + 1) % s_ap_count;
        clamp_wifi_scroll();
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + 1) % total;
    }
}

static void handle_action_exec(bool long_press) {
    if (s_scr == SCR_PIVOT) {
        if (s_pivot == PIVOT_APPS) launch_app_index(s_app_sel, long_press);
        else if (s_pivot == PIVOT_TOOLS) exec_tool_index(s_tool_sel);
        else if (s_pivot == PIVOT_SYSTEM) exec_setting_index(s_set_sel);
    } else if (s_scr == SCR_WIFI) {
        exec_wifi_index(s_wifi_sel);
    } else if (s_scr == SCR_WIFI_PASS) {
        do_wifi_connect(s_pass_ssid, s_pass_buf);
    } else if (s_scr == SCR_BT) {
        exec_bt_index(s_bt_sel);
    } else if (s_scr == SCR_SYSINFO) {
        s_scr = SCR_PIVOT;
    } else if (s_scr == SCR_DISK) {
        esp_restart();
    }
}

static void handle_power_or_back(void) {
    if (s_scr == SCR_PIVOT) {
        s_pivot = (metro_pivot_t)((s_pivot + 1) % PIVOT_COUNT);
        if (s_pivot == PIVOT_APPS) refresh_apps();
    } else if (s_scr == SCR_DISK) {
        esp_restart();
    } else if (s_scr == SCR_WIFI_PASS) {
        s_scr = SCR_WIFI;
    } else if (s_scr == SCR_WIFI || s_scr == SCR_BT) {
        s_pivot = PIVOT_SYSTEM;
        s_scr = SCR_PIVOT;
    } else {
        s_scr = SCR_PIVOT;
    }
}

// ============================================================================
// Touch Input Dispatcher
// ============================================================================
static bool handle_touch(const m5p_touch_event_t *tev) {
    if (!tev || tev->kind == M5P_TOUCH_NONE) return false;
    int x = tev->x;
    int y = tev->y;
    int sw = BYOK_LCD_W;
    int sh = BYOK_LCD_H;
    bool is_tap = (tev->kind == M5P_TOUCH_TAP);
    bool is_long = (tev->kind == M5P_TOUCH_LONG);

    if (s_scr == SCR_FILES) {
        if (!file_mgr_handle_touch(tev)) {
            file_mgr_close();
            refresh_apps();
            s_scr = SCR_PIVOT;
        }
        return true;
    }

    if (s_scr == SCR_DISK) {
        if (is_tap) {
            if ((y >= 500 && y <= 576) || (y >= sh - 58 && x >= sw / 2)) {
                esp_restart();
            } else if (y >= sh - 58 && x < sw / 2) {
                m5p_lcd_flush_full();
            }
        }
        return false;
    }

    if (s_scr == SCR_PIVOT) {
        // Horizontal swipe -> switch Pivot tabs!
        if (tev->kind == M5P_TOUCH_SWIPE_LEFT) {
            s_pivot = (metro_pivot_t)((s_pivot + 1) % PIVOT_COUNT);
            if (s_pivot == PIVOT_APPS) refresh_apps();
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_RIGHT) {
            s_pivot = (metro_pivot_t)((s_pivot + PIVOT_COUNT - 1) % PIVOT_COUNT);
            if (s_pivot == PIVOT_APPS) refresh_apps();
            return true;
        }
        // Vertical swipe on Apps list -> page scroll
        if (s_pivot == PIVOT_APPS && s_app_count > APPS_VIS_ROWS) {
            if (tev->kind == M5P_TOUCH_SWIPE_UP) {
                s_app_scroll += APPS_VIS_ROWS;
                if (s_app_scroll >= s_app_count) s_app_scroll = s_app_count - APPS_VIS_ROWS;
                s_app_sel = s_app_scroll;
                clamp_app_scroll();
                return true;
            }
            if (tev->kind == M5P_TOUCH_SWIPE_DOWN) {
                s_app_scroll -= APPS_VIS_ROWS;
                if (s_app_scroll < 0) s_app_scroll = 0;
                s_app_sel = s_app_scroll;
                clamp_app_scroll();
                return true;
            }
        }

        // Tap Pivot tab headers (y = 38..96)
        if (is_tap && y >= 38 && y < 96) {
            for (int t = 0; t < PIVOT_COUNT; t++) {
                if (x >= s_tab_x0[t] && x <= s_tab_x1[t]) {
                    s_pivot = (metro_pivot_t)t;
                    if (s_pivot == PIVOT_APPS) refresh_apps();
                    return true;
                }
            }
            return false;
        }

        // Tap Bottom Quick Dock (y >= sh - 58): LIGHT | REFRESH | FILES | DISK
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) {
                byok_backlight_cycle();
                byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                return true;
            } else if (slot == 1) {
                render_pivot_screen();
                m5p_lcd_flush_full();
                return false;
            } else if (slot == 2) {
                file_mgr_open();
                s_scr = SCR_FILES;
                return true;
            } else {
                enter_disk_mode();
                return true;
            }
        }

        // Tap / Long-press list items
        if ((is_tap || is_long) && y >= LIST_Y0 && y < sh - 58) {
            if (s_pivot == PIVOT_APPS && s_app_count > 0) {
                int row = (y - LIST_Y0) / APPS_ROW_H;
                int idx = s_app_scroll + row;
                if (row >= 0 && row < APPS_VIS_ROWS && idx < s_app_count) {
                    s_app_sel = idx;
                    launch_app_index(idx, is_long);
                    return true;
                }
            } else if (s_pivot == PIVOT_TOOLS) {
                int row = (y - LIST_Y0) / TOOLS_ROW_H;
                if (row >= 0 && row < TOOL_COUNT) {
                    s_tool_sel = row;
                    exec_tool_index(row);
                    return true;
                }
            } else if (s_pivot == PIVOT_SYSTEM) {
                int row = (y - LIST_Y0) / SYS_ROW_H;
                if (row >= 0 && row < SET_COUNT) {
                    s_set_sel = row;
                    exec_setting_index(row);
                    return true;
                }
            }
        }
        return false;
    }

    // Sub-screens: Top-left "<" back arrow (x < 72, y = 36..96) or swipe right
    if ((is_tap && x < 72 && y >= 36 && y < 96) || tev->kind == M5P_TOUCH_SWIPE_RIGHT) {
        handle_power_or_back();
        return true;
    }

    if (s_scr == SCR_WIFI) {
        if (tev->kind == M5P_TOUCH_SWIPE_UP && s_ap_count > WIFI_VIS_ROWS) {
            s_wifi_scroll += WIFI_VIS_ROWS;
            if (s_wifi_scroll >= s_ap_count) s_wifi_scroll = s_ap_count - WIFI_VIS_ROWS;
            s_wifi_sel = s_wifi_scroll;
            clamp_wifi_scroll();
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_DOWN && s_ap_count > WIFI_VIS_ROWS) {
            s_wifi_scroll -= WIFI_VIS_ROWS;
            if (s_wifi_scroll < 0) s_wifi_scroll = 0;
            s_wifi_sel = s_wifi_scroll;
            clamp_wifi_scroll();
            return true;
        }
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) handle_power_or_back();
            else if (slot == 1) open_wifi_setup();
            else if (slot == 2) {
                s_wifi_scroll -= WIFI_VIS_ROWS;
                if (s_wifi_scroll < 0) s_wifi_scroll = 0;
                s_wifi_sel = s_wifi_scroll;
                clamp_wifi_scroll();
            } else if (slot == 3 && s_wifi_scroll + WIFI_VIS_ROWS < s_ap_count) {
                s_wifi_scroll += WIFI_VIS_ROWS;
                s_wifi_sel = s_wifi_scroll;
                clamp_wifi_scroll();
            }
            return true;
        }
        if (is_tap && y >= LIST_Y0 && y < LIST_Y0 + WIFI_VIS_ROWS * WIFI_ROW_H && s_ap_count > 0) {
            int idx = s_wifi_scroll + (y - LIST_Y0) / WIFI_ROW_H;
            if (idx >= 0 && idx < s_ap_count) {
                exec_wifi_index(idx);
                return true;
            }
        }
    } else if (s_scr == SCR_WIFI_PASS) {
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) s_scr = SCR_WIFI;
            else if (slot == 1) { s_pass_len = 0; s_pass_buf[0] = 0; }
            else if (slot == 2) { render_wifi_pass(); m5p_lcd_flush_full(); return false; }
            else do_wifi_connect(s_pass_ssid, s_pass_buf);
            return true;
        }
        if (is_tap) {
            int k = touch_kbd_hit(x, y, &s_pass_kbd_layer);
            if (k == '\n') { do_wifi_connect(s_pass_ssid, s_pass_buf); return true; }
            if (k == '\b') { if (s_pass_len > 0) s_pass_buf[--s_pass_len] = 0; return true; }
            if (k == 0) return true;
            if (k >= 32 && k <= 126 && s_pass_len < 63) {
                s_pass_buf[s_pass_len++] = (char)k;
                s_pass_buf[s_pass_len] = 0;
                return true;
            }
        }
    } else if (s_scr == SCR_BT) {
        if (is_tap && y >= sh - 58) {
            int slot = (x * 3) / sw;
            if (slot == 0) handle_power_or_back();
            else if (slot == 1) exec_bt_index(0);
            else { render_bt(); m5p_lcd_flush_full(); return false; }
            return true;
        }
        if (is_tap && y >= LIST_Y0 && y < sh - 58) {
            int idx = (y - LIST_Y0) / 78;
            if (idx >= 0 && idx < 2 + s_bt_count) {
                s_bt_sel = idx;
                exec_bt_index(idx);
                return true;
            }
        }
    } else if (s_scr == SCR_SYSINFO) {
        if (is_tap && y >= sh - 58) {
            if (x < sw / 2) s_scr = SCR_PIVOT;
            else { render_sysinfo(); m5p_lcd_flush_full(); return false; }
            return true;
        }
    }
    return false;
}

// ============================================================================
// Boot Background Init & Event-Driven Main Loop
// ============================================================================
static volatile bool s_boot_sd_done = false;
static volatile bool s_boot_net_dirty = false;

static void boot_bg_init_task(void *arg) {
    (void)arg;
    byok_sd_mount();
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

    // Sample initial battery before display / radios draw peak current
    update_battery_cache(true);

    int bl = 20;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    s_wifi_en   = byok_settings_load_wifi_enabled();
    s_bt_en     = byok_settings_load_bt_enabled();
    s_dark_mode = byok_settings_load_dark_mode();
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(s_dark_mode);
    byok_buttons_init();
    m5p_touch_init();

    s_key_q = xQueueCreate(32, sizeof(byok_key_t));
    byok_usb_serial_input_start(s_key_q);
    xTaskCreatePinnedToCore(boot_bg_init_task, "boot_init", 6144, NULL, 4, NULL, 0);

    // Paint clean static paper boot splash while MicroSD mounts in parallel
    render_boot_splash();

    int64_t sd_wait_t0 = esp_timer_get_time() / 1000LL;
    while (!s_boot_sd_done && ((esp_timer_get_time() / 1000LL) - sd_wait_t0) < 4000) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGI(TAG, "TomatOS Paper ready (%s theme, %d apps, VBAT=%dmV %d%%)",
             s_dark_mode ? "dark" : "light", s_app_count,
             byok_power_battery_mv(), s_batt_pct);

    s_pivot = PIVOT_APPS;
    s_scr = SCR_PIVOT;
    render_current();

    int64_t  last_poll_ms = esp_timer_get_time() / 1000LL;
    int      last_batt_disp = s_batt_pct;
    bool     last_wf_disp = byok_wifi_is_connected();
    bool     last_bt_disp = byok_ble_kb_is_connected();
    bool     last_chg_disp = (s_chg == BYOK_CHG_CHARGING);
    uint32_t last_web_reqs = 0;

    for (;;) {
        bool dirty = false;

        if (s_boot_net_dirty) {
            s_boot_net_dirty = false;
            dirty = true;
        }

        // 1. Capacitive Touch Events (FT6336G)
        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            if (handle_touch(&tev)) dirty = true;
        }

        // 2. Physical Side Keys (KEY1 / KEY2)
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                if (s_scr == SCR_FILES) file_mgr_close();
                refresh_apps();
                s_pivot = PIVOT_APPS;
                s_scr = SCR_PIVOT;
                render_current();
                m5p_lcd_flush_full();
                dirty = false;
            } else if (s_scr == SCR_FILES) {
                if (!file_mgr_handle_btn(&bev)) {
                    file_mgr_close();
                    refresh_apps();
                    s_scr = SCR_PIVOT;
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
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                handle_power_or_back();
                dirty = true;
            }
        }

        // 3. BLE HID & USB Serial Keyboard Events
        byok_key_t kev;
        while (xQueueReceive(s_key_q, &kev, 0) == pdTRUE) {
            if (kev.kind == BYOK_KEY_EVT_BT_CONNECTED) {
                byok_led_flash(0, 40, 20, 500);
                dirty = true;
            } else if (kev.kind == BYOK_KEY_EVT_BT_DISCONNECTED) {
                dirty = true;
            } else if (s_scr == SCR_FILES) {
                if (!file_mgr_handle_key(&kev)) {
                    file_mgr_close();
                    refresh_apps();
                    s_scr = SCR_PIVOT;
                }
                dirty = true;
            } else if (s_scr == SCR_WIFI_PASS) {
                if (kev.kind == BYOK_KEY_ENTER) { do_wifi_connect(s_pass_ssid, s_pass_buf); dirty = true; }
                else if (kev.kind == BYOK_KEY_ESC) { s_scr = SCR_WIFI; dirty = true; }
                else if (kev.kind == BYOK_KEY_BKSP) { if (s_pass_len > 0) s_pass_buf[--s_pass_len] = 0; dirty = true; }
                else if (kev.kind == BYOK_KEY_CHAR && !kev.ctrl && kev.ch >= 32 && kev.ch <= 126 && s_pass_len < 63) {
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
                        s_pivot = (metro_pivot_t)((s_pivot + 1) % PIVOT_COUNT);
                        if (s_pivot == PIVOT_APPS) refresh_apps();
                        dirty = true;
                    }
                } else if (kev.kind == BYOK_KEY_LEFT) {
                    if (s_scr == SCR_PIVOT) {
                        s_pivot = (metro_pivot_t)((s_pivot + PIVOT_COUNT - 1) % PIVOT_COUNT);
                        if (s_pivot == PIVOT_APPS) refresh_apps();
                        dirty = true;
                    }
                } else if (kev.kind == BYOK_KEY_ESC) {
                    handle_power_or_back();
                    dirty = true;
                }
            }
        }

        // 4. Lazy Telemetry Check (ZERO unnecessary E-Ink flashes!)
        int64_t now_ms = esp_timer_get_time() / 1000LL;
        int64_t check_interval = (s_scr == SCR_FILES && web_files_is_running()) ? 3000 : 30000;
        if (!dirty && s_scr != SCR_DISK && (now_ms - last_poll_ms) >= check_interval) {
            last_poll_ms = now_ms;
            update_battery_cache(true);
            bool wf_now  = byok_wifi_is_connected();
            bool bt_now  = byok_ble_kb_is_connected();
            bool chg_now = (s_chg == BYOK_CHG_CHARGING);
            uint32_t reqs_now = 0;
            if (web_files_is_running()) web_files_get_status(NULL, 0, &reqs_now);

            if (wf_now != last_wf_disp || bt_now != last_bt_disp ||
                chg_now != last_chg_disp || abs(s_batt_pct - last_batt_disp) >= 2 ||
                (s_scr == SCR_FILES && reqs_now != last_web_reqs)) {
                dirty = true;
            }
        }

        if (dirty) {
            render_current();
            last_poll_ms   = esp_timer_get_time() / 1000LL;
            last_batt_disp = s_batt_pct;
            last_wf_disp   = byok_wifi_is_connected();
            last_bt_disp   = byok_ble_kb_is_connected();
            last_chg_disp  = (s_chg == BYOK_CHG_CHARGING);
            if (web_files_is_running()) web_files_get_status(NULL, 0, &last_web_reqs);
        }

        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
