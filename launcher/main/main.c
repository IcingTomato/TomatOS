// TomatOS Launcher (LovyanLauncher-style SD Card App Loader)
// Flashed into `factory` (0x10000). Launches any ESP32-S3 .bin from /sdcard/apps/ into `ota_0`.
// Hold LIGHT (GPIO 11) for 2s at boot from ANY app (even stock BYOK) to return here!

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "byok_bsp.h"
#include "boot_dino.h"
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

#define MAX_SD_APPS 24
#define VISIBLE_ROWS 6

static const char *TAG = "tomatos";

typedef enum {
    SCR_MAIN = 0,
    SCR_APPS,
    SCR_FILES,
    SCR_WIFI,
    SCR_WIFI_PASS,
    SCR_BT,
    SCR_SETTINGS,
    SCR_CONTRAST,
    SCR_DISK,
    SCR_SYSINFO,
} screen_t;

typedef enum {
    MENU_APPS = 0,
    MENU_FILES,
    MENU_DISK,
    MENU_WIFI,
    MENU_BT,
    MENU_SETTINGS,
    MENU_SYSINFO,
    MENU_POWEROFF,
    MENU_COUNT,
} main_item_t;

static const char *MAIN_NAMES[MENU_COUNT] = {
    "Apps",
    "Files",
    "Disk Mode",
    "Wi-Fi Setup",
    "Bluetooth",
    "Settings",
    "System Info",
    "Power Off",
};

static QueueHandle_t s_key_q = NULL;
static byok_app_entry_t s_apps[MAX_SD_APPS];
static int s_app_count = 0;

static screen_t s_scr = SCR_MAIN;
static int s_sel = 0;
static int s_scroll = 0;
static int s_app_sel = 0;
static int s_app_scroll = 0;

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

// Settings state
static int s_set_sel = 0;
static uint8_t s_contrast_orig = BYOK_LCD_DEFAULT_CONTRAST;
static uint8_t s_bias_orig = 1;

static void draw_pointer(int x, int y) {
    // Crisp 3x5 right-pointing triangle aligned with 5px/6px TomatOS UI font
    static const uint8_t tri[5] = {0x4, 0x6, 0x7, 0x6, 0x4};
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 3; c++) {
            if ((tri[r] >> (2 - c)) & 1) byok_gfx_pixel(x + c, y + r, true);
        }
    }
}

// Cached battery display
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

static void draw_top_bar(const char *title) {
    byok_gfx_statusbar_icons(title,
                             byok_wifi_is_connected(),
                             byok_ble_kb_is_connected(),
                             s_batt_pct,
                             s_chg == BYOK_CHG_CHARGING);
}

static void draw_footer(const char *msg) {
    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    byok_gfx_fill_rect(0, 69, BYOK_LCD_W, 11, false);
    if (msg) byok_gfx_str_ui_max(4, 71, msg, BYOK_LCD_W - 4, false);
}

static void flash_progress_cb(int pct, uint32_t written, uint32_t total, const char *stage) {
    byok_gfx_clear(true);
    draw_top_bar("LOADING APP");
    byok_gfx_str_ui_max(6, 17, stage ? stage : "Flashing...", BYOK_LCD_W - 6, false);
    byok_gfx_progress(6, 30, 228, 12, pct);
    char info[48];
    snprintf(info, sizeof(info), "%3d%%  (%lu / %lu KB)",
             pct, (unsigned long)(written / 1024), (unsigned long)(total / 1024));
    byok_gfx_str_ui(6, 48, info, false);
    draw_footer("Hold LIGHT 2s at boot = TomatOS");
    byok_lcd_flush();
    uint8_t g = (uint8_t)((pct * 36) / 100);
    uint8_t b = (uint8_t)(((100 - pct) * 36) / 100);
    byok_led_set(BYOK_LED_SOLID, 0, g, b);
}

static void refresh_apps(void) {
    if (!byok_sd_is_mounted()) {
        byok_sd_mount();
    }
    if (byok_sd_is_mounted()) {
        byok_sd_ensure_dirs();
        s_app_count = byok_ota_scan_apps(s_apps, MAX_SD_APPS);
    } else {
        s_app_count = 0;
    }
    if (s_app_sel >= s_app_count) s_app_sel = s_app_count > 0 ? s_app_count - 1 : 0;
    if (s_app_sel < 0) s_app_sel = 0;
}

static void render_main(void) {
    // Ultra-clean minimalist main menu: 6 spacious rows + bottom-right status icons only
    byok_gfx_clear(true);

    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + VISIBLE_ROWS) s_scroll = s_sel - VISIBLE_ROWS + 1;

    for (int row = 0; row < VISIBLE_ROWS; row++) {
        int idx = s_scroll + row;
        if (idx >= MENU_COUNT) break;
        int y = 3 + row * 10;
        if (idx == s_sel) draw_pointer(3, y);

        const char *tag = "";
        if (idx == MENU_FILES && web_files_is_running()) tag = "WEB";
        byok_gfx_str_ui(9, y, MAIN_NAMES[idx], false);
        if (tag[0]) {
            int tx = BYOK_LCD_W - byok_gfx_ui_width(tag) - 8;
            byok_gfx_str_ui(tx, y, tag, false);
        }
    }

    if (s_scroll > 0) byok_gfx_str_ui(234, 3, "^", false);
    if (s_scroll + VISIBLE_ROWS < MENU_COUNT) byok_gfx_str_ui(234, 53, "v", false);

    // Bottom-right pixel-art Wi-Fi, Bluetooth & Battery icons only (no bottom-left label)
    byok_gfx_draw_status_icons(BYOK_LCD_W - 4, 70,
                               byok_wifi_is_connected(),
                               byok_ble_kb_is_connected(),
                               s_batt_pct,
                               s_chg == BYOK_CHG_CHARGING);
    byok_lcd_flush();
}

static void render_apps(void) {
    byok_gfx_clear(true);
    draw_top_bar("APPS");

    if (s_app_count == 0) {
        byok_gfx_str_ui(8, 24, "No .bin apps in /apps/", false);
        byok_gfx_str_ui(8, 38, "Use Files -> Wi-Fi Share or Disk Mode", false);
        draw_footer("PWR:Back");
        byok_lcd_flush();
        return;
    }

    int vis = 5;
    if (s_app_sel < s_app_scroll) s_app_scroll = s_app_sel;
    if (s_app_sel >= s_app_scroll + vis) s_app_scroll = s_app_sel - vis + 1;

    for (int row = 0; row < vis; row++) {
        int idx = s_app_scroll + row;
        if (idx >= s_app_count) break;
        int y = 14 + row * 10;
        if (idx == s_app_sel) draw_pointer(3, y);

        const byok_app_entry_t *a = &s_apps[idx];
        char tag[12] = "";
        if (!a->valid_esp32s3) snprintf(tag, sizeof(tag), "BAD");
        else if (a->is_cached_in_ota0) snprintf(tag, sizeof(tag), "FAST");
        else snprintf(tag, sizeof(tag), "%luK", (unsigned long)(a->size_bytes / 1024));

        int tx = BYOK_LCD_W - byok_gfx_ui_width(tag) - 8;
        byok_gfx_str_ui_max(9, y, a->name, tx - 6, false);
        byok_gfx_str_ui(tx, y, tag, false);
    }

    if (s_app_scroll > 0) byok_gfx_str_ui(234, 14, "^", false);
    if (s_app_scroll + vis < s_app_count) byok_gfx_str_ui(234, 54, "v", false);

    draw_footer("EXEC:Launch   HOLD:Reflash   PWR:Back");
    byok_lcd_flush();
}

static void render_wifi(void) {
    byok_gfx_clear(true);
    draw_top_bar("WI-FI SETUP");
    if (s_ap_count == 0) {
        byok_gfx_str_ui(8, 22, "No networks scanned.", false);
        byok_gfx_str_ui(8, 36, "Press EXEC to scan 2.4GHz Wi-Fi", false);
        draw_footer("Or edit /config/wifi.json in Disk Mode");
    } else {
        int vis = 5;
        if (s_wifi_sel < s_wifi_scroll) s_wifi_scroll = s_wifi_sel;
        if (s_wifi_sel >= s_wifi_scroll + vis) s_wifi_scroll = s_wifi_sel - vis + 1;
        for (int row = 0; row < vis; row++) {
            int idx = s_wifi_scroll + row;
            if (idx >= s_ap_count) break;
            int y = 14 + row * 10;
            if (idx == s_wifi_sel) draw_pointer(3, y);
            char rssi_s[16];
            snprintf(rssi_s, sizeof(rssi_s), "%ddB%s", s_aps[idx].rssi, s_aps[idx].secure ? "*" : "");
            int rx = BYOK_LCD_W - byok_gfx_ui_width(rssi_s) - 6;
            byok_gfx_str_ui_max(9, y, s_aps[idx].ssid, rx - 4, false);
            byok_gfx_str_ui(rx, y, rssi_s, false);
        }
        draw_footer("EXEC:Join   LIGHT:Scan   PWR:Back");
    }
    byok_lcd_flush();
}

static void render_wifi_pass(void) {
    byok_gfx_clear(true);
    draw_top_bar("WI-FI PASSWORD");
    char hdr[48];
    snprintf(hdr, sizeof(hdr), "SSID: %.34s", s_pass_ssid);
    byok_gfx_str_ui_max(4, 15, hdr, BYOK_LCD_W - 4, false);

    byok_gfx_rect(4, 26, 232, 13, true);
    int vis_start = (s_pass_len > 40) ? (s_pass_len - 40) : 0;
    int cx = byok_gfx_str_ui_max(8, 30, s_pass_buf + vis_start, 228, false);
    if (cx < 230) byok_gfx_fill_rect(cx, 30, 4, 6, true);

    char picker[56];
    snprintf(picker, sizeof(picker), "Char:[%c]  UP/DN:Pick  EXEC:+  LIGHT:Del",
             BTN_CHARSET[s_btn_char_idx]);
    byok_gfx_str_ui_max(4, 48, picker, BYOK_LCD_W - 4, false);
    draw_footer("HOLD EXEC / Enter: Connect   PWR / Esc: Back");
    byok_lcd_flush();
}

static void render_bt(void) {
    byok_gfx_clear(true);
    draw_top_bar("BLUETOOTH KB");

    char cur[64] = "";
    if (byok_ble_kb_is_connected()) {
        snprintf(cur, sizeof(cur), "Connected: %.30s", byok_ble_kb_connected_name());
    } else if (byok_ble_kb_has_saved(cur, sizeof(cur))) {
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "Saved: %.32s", cur);
        snprintf(cur, sizeof(cur), "%s", tmp);
    } else {
        snprintf(cur, sizeof(cur), "Status: No paired keyboard");
    }
    byok_gfx_str_ui_max(4, 14, cur, BYOK_LCD_W - 4, false);

    int total = 2 + s_bt_count;
    if (s_bt_sel >= total) s_bt_sel = total - 1;
    if (s_bt_sel < 0) s_bt_sel = 0;

    int start = (s_bt_sel >= 4) ? (s_bt_sel - 3) : 0;
    for (int row = 0; row < 4; row++) {
        int idx = start + row;
        if (idx >= total) break;
        int y = 25 + row * 10;
        if (idx == s_bt_sel) draw_pointer(3, y);
        char line[48];
        if (idx == 0) snprintf(line, sizeof(line), "Scan BLE Keyboards (5s)");
        else if (idx == 1) snprintf(line, sizeof(line), "Forget Saved Keyboard");
        else snprintf(line, sizeof(line), "Pair: %.32s", byok_ble_kb_scan_name(idx - 2));
        byok_gfx_str_ui_max(9, y, line, BYOK_LCD_W - 4, false);
    }
    draw_footer("Pairing mode -> Scan -> EXEC   PWR:Back");
    byok_lcd_flush();
}

static void render_settings(void) {
    byok_gfx_clear(true);
    draw_top_bar("SETTINGS");

    const char *items[4];
    char b0[40], b1[40];
    snprintf(b0, sizeof(b0), "Contrast: 0x%02X (Bias %s)", byok_lcd_get_contrast(),
             byok_lcd_bias_str(byok_lcd_get_bias()));
    snprintf(b1, sizeof(b1), "Backlight: %d%%", byok_backlight_get());
    items[0] = b0;
    items[1] = b1;
    items[2] = "ROM Download Mode";
    items[3] = "Back";

    for (int i = 0; i < 4; i++) {
        int y = 16 + i * 11;
        if (i == s_set_sel) draw_pointer(3, y);
        byok_gfx_str_ui_max(9, y, items[i], BYOK_LCD_W - 4, false);
    }
    draw_footer("Hold LIGHT anywhere = Contrast");
    byok_lcd_flush();
}

static void render_contrast(void) {
    uint8_t c = byok_lcd_get_contrast();
    uint8_t br = byok_lcd_get_bias();
    int pct = ((int)(c - 0x10) * 100) / (0xC0 - 0x10);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    byok_gfx_clear(true);
    char hdr[24];
    snprintf(hdr, sizeof(hdr), "0x%02X  Bias %s", c, byok_lcd_bias_str(br));
    byok_gfx_statusbar("CONTRAST", hdr);

    byok_gfx_str_ui(6, 17, "TomatOS Crisp Text 0123456789", false);
    // Solid black ink swatch + contrast bar
    byok_gfx_fill_rect(6, 29, 32, 10, true);
    byok_gfx_progress(44, 29, 190, 10, pct);
    byok_gfx_str_ui(6, 48, "UP:+Dark   DN:-Light   LIGHT:Bias", false);
    draw_footer("EXEC:Save   PWR:Cancel");
    byok_lcd_flush();
}

static void render_sysinfo(void) {
    byok_gfx_clear(true);
    draw_top_bar("SYSTEM INFO");

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int mv = byok_power_battery_mv();
    char l1[56], l2[64], l3[56], l4[56];
    snprintf(l1, sizeof(l1), "TomatOS v%s  ESP32-S3 16MB Flash / 2MB PSRAM", BYOK_OS_VERSION);
    if (s_chg == BYOK_CHG_FULL) {
        snprintf(l2, sizeof(l2), "MAC %02X:%02X:%02X:%02X:%02X:%02X  100%% FULL",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else if (s_chg == BYOK_CHG_CHARGING) {
        snprintf(l2, sizeof(l2), "MAC %02X:%02X:%02X:%02X:%02X:%02X  CHARGING",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(l2, sizeof(l2), "MAC %02X:%02X:%02X:%02X:%02X:%02X  %d%% %.2fV",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                 s_batt_pct, mv > 0 ? (mv / 1000.0f) : 0.0f);
    }

    char ip[20] = "offline", ssid[33] = "-";
    byok_wifi_get_ip(ip, sizeof(ip));
    byok_wifi_get_ssid(ssid, sizeof(ssid));
    snprintf(l3, sizeof(l3), "Wi-Fi: %.18s  IP: %s", ssid, ip);

    uint32_t tot_mb = 0, free_mb = 0;
    if (byok_sd_space_mb(&tot_mb, &free_mb)) {
        snprintf(l4, sizeof(l4), "SD: %lu/%lu MB  Apps: %d  Free RAM: %lu KB",
                 (unsigned long)free_mb, (unsigned long)tot_mb, s_app_count,
                 (unsigned long)(esp_get_free_heap_size() / 1024));
    } else {
        snprintf(l4, sizeof(l4), "SD: NO CARD  Free RAM: %lu KB",
                 (unsigned long)(esp_get_free_heap_size() / 1024));
    }

    byok_gfx_str_ui_max(4, 16, l1, BYOK_LCD_W - 4, false);
    byok_gfx_str_ui_max(4, 28, l2, BYOK_LCD_W - 4, false);
    byok_gfx_str_ui_max(4, 40, l3, BYOK_LCD_W - 4, false);
    byok_gfx_str_ui_max(4, 52, l4, BYOK_LCD_W - 4, false);
    draw_footer("Hold LIGHT 2s at boot = TomatOS Launcher");
    byok_lcd_flush();
}

static void render_disk(void) {
    byok_gfx_clear(true);
    draw_top_bar("USB DISK MODE");
    byok_gfx_str_ui(6, 18, "SD Card mounted on USB-C!", false);
    byok_gfx_str_ui(6, 32, "Copy .bin -> /apps/", false);
    byok_gfx_str_ui(6, 46, "Edit /config/*.json then Eject safely", false);
    draw_footer("Press POWER or EXEC to reboot");
    byok_lcd_flush();
}

static void render_current(void) {
    update_battery_cache(false);
    switch (s_scr) {
        case SCR_MAIN:      render_main(); break;
        case SCR_APPS:      render_apps(); break;
        case SCR_FILES:
            file_mgr_render(byok_wifi_is_connected(), byok_ble_kb_is_connected(),
                            s_batt_pct, s_chg == BYOK_CHG_CHARGING);
            break;
        case SCR_WIFI:      render_wifi(); break;
        case SCR_WIFI_PASS: render_wifi_pass(); break;
        case SCR_BT:        render_bt(); break;
        case SCR_SETTINGS:  render_settings(); break;
        case SCR_CONTRAST:  render_contrast(); break;
        case SCR_SYSINFO:   render_sysinfo(); break;
        case SCR_DISK:      render_disk(); break;
    }
}

static void do_wifi_connect(const char *ssid, const char *pass) {
    byok_gfx_toast("WI-FI", "Connecting...", ssid);
    byok_led_set(BYOK_LED_BLINK, 0, 20, 40);
    byok_ble_kb_set_wifi_priority(true);
    esp_err_t e = byok_wifi_connect(ssid, pass, 12000);
    byok_ble_kb_set_wifi_priority(false);
    if (e == ESP_OK) {
        byok_wifi_save_cred(ssid, pass);
        char ip[24] = "";
        byok_wifi_get_ip(ip, sizeof(ip));
        byok_led_flash(0, 40, 0, 1000);
        byok_gfx_toast("WI-FI CONNECTED", ip, "Saved for SSH & SD apps!");
        vTaskDelay(pdMS_TO_TICKS(1500));
        s_scr = SCR_MAIN;
    } else {
        byok_led_flash(40, 0, 0, 1000);
        byok_gfx_toast("WI-FI FAILED", "Check password / 2.4GHz", "Press any key...");
        vTaskDelay(pdMS_TO_TICKS(1800));
        s_scr = SCR_WIFI;
    }
    byok_led_set(BYOK_LED_BREATHE, 0, 12, 24);
}

static void launch_selected_app(bool force_reflash) {
    if (s_app_sel < 0 || s_app_sel >= s_app_count) return;
    web_files_stop();
    char err[64] = "";
    esp_err_t e = byok_ota_launch_app(&s_apps[s_app_sel], force_reflash, flash_progress_cb, err, sizeof(err));
    if (e != ESP_OK) {
        byok_led_flash(45, 0, 0, 1200);
        byok_gfx_toast("LAUNCH ERROR", err, "Press any button...");
        vTaskDelay(pdMS_TO_TICKS(2000));
        byok_led_set(BYOK_LED_BREATHE, 0, 12, 24);
        render_current();
    }
}

static void handle_action_up(void) {
    if (s_scr == SCR_MAIN) {
        s_sel = (s_sel + MENU_COUNT - 1) % MENU_COUNT;
    } else if (s_scr == SCR_APPS && s_app_count > 0) {
        s_app_sel = (s_app_sel + s_app_count - 1) % s_app_count;
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + s_ap_count - 1) % s_ap_count;
    } else if (s_scr == SCR_WIFI_PASS) {
        int n = (int)strlen(BTN_CHARSET);
        s_btn_char_idx = (s_btn_char_idx + n - 1) % n;
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + total - 1) % total;
    } else if (s_scr == SCR_SETTINGS) {
        s_set_sel = (s_set_sel + 3) % 4;
    } else if (s_scr == SCR_CONTRAST) {
        int v = (int)byok_lcd_get_contrast() + 2;
        if (v > 0xC0) v = 0xC0;
        byok_lcd_set_contrast((uint8_t)v);
    }
}

static void handle_action_down(void) {
    if (s_scr == SCR_MAIN) {
        s_sel = (s_sel + 1) % MENU_COUNT;
    } else if (s_scr == SCR_APPS && s_app_count > 0) {
        s_app_sel = (s_app_sel + 1) % s_app_count;
    } else if (s_scr == SCR_WIFI && s_ap_count > 0) {
        s_wifi_sel = (s_wifi_sel + 1) % s_ap_count;
    } else if (s_scr == SCR_WIFI_PASS) {
        int n = (int)strlen(BTN_CHARSET);
        s_btn_char_idx = (s_btn_char_idx + 1) % n;
    } else if (s_scr == SCR_BT) {
        int total = 2 + s_bt_count;
        s_bt_sel = (s_bt_sel + 1) % total;
    } else if (s_scr == SCR_SETTINGS) {
        s_set_sel = (s_set_sel + 1) % 4;
    } else if (s_scr == SCR_CONTRAST) {
        int v = (int)byok_lcd_get_contrast() - 2;
        if (v < 0x10) v = 0x10;
        byok_lcd_set_contrast((uint8_t)v);
    }
}

static void handle_action_exec(bool long_press) {
    if (s_scr == SCR_MAIN) {
        switch (s_sel) {
            case MENU_APPS:
                refresh_apps();
                s_scr = SCR_APPS;
                break;
            case MENU_FILES:
                file_mgr_open();
                s_scr = SCR_FILES;
                break;
            case MENU_DISK:
                web_files_stop();
                byok_gfx_toast("USB DISK MODE", "Switching USB-C to MSC...", "Wait 1s...");
                if (byok_sd_enter_disk_mode() == ESP_OK) {
                    byok_led_set(BYOK_LED_BREATHE, 0, 32, 32);
                    s_scr = SCR_DISK;
                } else {
                    byok_gfx_toast("DISK ERROR", "No SD card mounted", "");
                    vTaskDelay(pdMS_TO_TICKS(1500));
                }
                break;
            case MENU_WIFI:
                s_scr = SCR_WIFI;
                byok_gfx_toast("WI-FI", "Scanning 2.4GHz APs...", "");
                byok_ble_kb_set_wifi_priority(true);
                s_ap_count = byok_wifi_scan(s_aps, 16);
                byok_ble_kb_set_wifi_priority(false);
                s_wifi_sel = 0;
                s_wifi_scroll = 0;
                break;
            case MENU_BT:
                s_scr = SCR_BT;
                s_bt_sel = 0;
                break;
            case MENU_SETTINGS:
                s_scr = SCR_SETTINGS;
                s_set_sel = 0;
                break;
            case MENU_SYSINFO:
                update_battery_cache(true);
    ESP_LOGI(TAG, "Battery: %dmV (%d%%, chg=%d)", byok_power_battery_mv(), s_batt_pct, (int)s_chg);
                s_scr = SCR_SYSINFO;
                break;
            case MENU_POWEROFF:
                web_files_stop();
                byok_power_off();
                break;
        }
    } else if (s_scr == SCR_APPS) {
        launch_selected_app(long_press);
    } else if (s_scr == SCR_WIFI) {
        if (s_ap_count == 0) {
            byok_gfx_toast("WI-FI", "Scanning 2.4GHz APs...", "");
            byok_ble_kb_set_wifi_priority(true);
            s_ap_count = byok_wifi_scan(s_aps, 16);
            byok_ble_kb_set_wifi_priority(false);
            s_wifi_sel = 0;
            s_wifi_scroll = 0;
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
            byok_gfx_toast("BLUETOOTH", "Scanning 5 seconds...", "Put KB in pairing mode!");
            byok_led_set(BYOK_LED_BLINK, 0, 10, 40);
            s_bt_count = byok_ble_kb_scan(5);
            byok_led_set(BYOK_LED_BREATHE, 0, 12, 24);
            if (s_bt_count > 0) s_bt_sel = 2;
        } else if (s_bt_sel == 1) {
            byok_ble_kb_forget_saved();
            byok_gfx_toast("BLUETOOTH", "Saved keyboard cleared", "");
            vTaskDelay(pdMS_TO_TICKS(900));
        } else {
            int dev_i = s_bt_sel - 2;
            byok_gfx_toast("PAIRING", byok_ble_kb_scan_name(dev_i), "Connecting & bonding...");
            byok_ble_kb_connect_index(dev_i);
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
    } else if (s_scr == SCR_SETTINGS) {
        if (s_set_sel == 0) {
            s_contrast_orig = byok_lcd_get_contrast();
            s_bias_orig = byok_lcd_get_bias();
            s_scr = SCR_CONTRAST;
        } else if (s_set_sel == 1) {
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        } else if (s_set_sel == 2) {
            byok_gfx_toast("BOOTLOADER", "Rebooting to ROM flash", "Connect esptool now!");
            vTaskDelay(pdMS_TO_TICKS(500));
            byok_enter_download_mode();
        } else {
            s_scr = SCR_MAIN;
        }
    } else if (s_scr == SCR_CONTRAST) {
        byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        byok_settings_save_bias(byok_lcd_get_bias());
        byok_led_flash(0, 40, 0, 400);
        s_scr = SCR_MAIN;
    } else if (s_scr == SCR_SYSINFO) {
        s_scr = SCR_MAIN;
    } else if (s_scr == SCR_DISK) {
        esp_restart();
    }
}

static void handle_back(void) {
    if (s_scr == SCR_DISK) {
        esp_restart();
    } else if (s_scr == SCR_CONTRAST) {
        byok_lcd_set_contrast(s_contrast_orig);
        byok_lcd_set_bias(s_bias_orig);
        s_scr = SCR_MAIN;
    } else if (s_scr == SCR_WIFI_PASS) {
        s_scr = SCR_WIFI;
    } else if (s_scr != SCR_MAIN) {
        s_scr = SCR_MAIN;
    } else {
        refresh_apps();
        byok_led_flash(0, 28, 28, 300);
    }
}

static volatile bool s_boot_sd_done = false;
static volatile bool s_boot_net_dirty = false;

static void boot_bg_init_task(void *arg) {
    (void)arg;
    // 1. Mount microSD, remove legacy Retro Arcade if present, & scan /sdcard/apps/*.bin
    byok_sd_mount();
    if (byok_sd_is_mounted()) {
        unlink("/sdcard/apps/02_Retro_Arcade.bin");
        unlink("/sdcard/apps/02_Retro_Arcade.json");
    }
    byok_sd_ensure_dirs();
    refresh_apps();
    s_boot_sd_done = true;

    // 2. Initialize BLE controller FIRST (idle) so Wi-Fi starts with software coexist=1!
    bool ble_ok = (byok_ble_kb_init(s_key_q) == ESP_OK);

    // 3. Connect saved Wi-Fi while Dino animation plays & BLE is idle
    byok_wifi_cred_t dummy[1];
    if (byok_wifi_load_creds(dummy, 1) > 0 && strcmp(dummy[0].ssid, "YOUR_WIFI_SSID") != 0) {
        byok_wifi_autoconnect(6000, NULL, 0);
        s_boot_net_dirty = true;
    }

    // 4. Now auto-reconnect bonded BLE keyboard cleanly under active coexist=1
    if (ble_ok) {
        byok_ble_kb_autoreconnect();
    }
    s_boot_net_dirty = true;
    vTaskDelete(NULL);
}

void app_main(void) {
    // CRITICAL: Latch GPIO 42 LOW immediately so battery power stays on!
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
    byok_led_set(BYOK_LED_BREATHE, 0, 12, 24);
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();

    // Prepare unified keyboard queue & start SD/Wi-Fi/BLE boot init in background on CPU0
    s_key_q = xQueueCreate(32, sizeof(byok_key_t));
    byok_usb_serial_input_start(s_key_q);
    xTaskCreatePinnedToCore(boot_bg_init_task, "boot_init", 6144, NULL, 4, NULL, 0);

    // Play Chrome 404 Dino boot animation smoothly on CPU1 while SD + Wi-Fi initialize!
    play_dino_boot_animation();

    // Ensure SD scan finished (typically completes in <100ms, long before Dino finishes)
    while (!s_boot_sd_done) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    update_battery_cache(true);
    ESP_LOGI(TAG, "Battery: %dmV (%d%%, chg=%d)", byok_power_battery_mv(), s_batt_pct, (int)s_chg);
    render_current();

    int64_t last_refresh_ms = esp_timer_get_time() / 1000LL;
    for (;;) {
        bool dirty = false;
        if (s_boot_net_dirty) {
            s_boot_net_dirty = false;
            dirty = true;
        }

        // 1. Poll physical buttons
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                if (s_scr == SCR_FILES) file_mgr_close();
                s_scr = SCR_MAIN;
                refresh_apps();
                dirty = true;
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                web_files_stop();
                byok_power_off();
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_LONG) {
                if (s_scr != SCR_DISK) {
                    if (s_scr == SCR_FILES) file_mgr_close();
                    s_contrast_orig = byok_lcd_get_contrast();
                    s_bias_orig = byok_lcd_get_bias();
                    s_scr = SCR_CONTRAST;
                    dirty = true;
                }
            } else if (s_scr == SCR_FILES) {
                if (!file_mgr_handle_btn(&bev)) {
                    file_mgr_close();
                    refresh_apps();
                    s_scr = SCR_MAIN;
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
                    // Cycle UC1611s Bias Ratio live: 1/10 -> 1/11 -> 1/12 -> 1/5
                    static const uint8_t order[4] = {1, 2, 3, 0};
                    uint8_t cur = byok_lcd_get_bias();
                    uint8_t next = 1;
                    for (int k = 0; k < 4; k++) {
                        if (order[k] == cur) { next = order[(k + 1) & 3]; break; }
                    }
                    byok_lcd_set_bias(next);
                } else if (s_scr == SCR_WIFI) {
                    byok_gfx_toast("WI-FI", "Rescanning...", "");
                    byok_ble_kb_set_wifi_priority(true);
                    s_ap_count = byok_wifi_scan(s_aps, 16);
                    byok_ble_kb_set_wifi_priority(false);
                    s_wifi_sel = 0;
                    s_wifi_scroll = 0;
                } else if (s_scr == SCR_WIFI_PASS) {
                    if (s_pass_len > 0) s_pass_buf[--s_pass_len] = 0;
                } else {
                    byok_backlight_cycle();
                    byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                }
                dirty = true;
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                handle_back();
                dirty = true;
            }
        }

        // 2. Poll BLE / USB Serial keyboard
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
                    s_scr = SCR_MAIN;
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
                else if (kev.kind == BYOK_KEY_ESC) { handle_back(); dirty = true; }
            }
        }

        int64_t now = esp_timer_get_time() / 1000LL;
        int64_t interval = (s_scr == SCR_FILES && web_files_is_running()) ? 1500 : 5000;
        if (dirty || (now - last_refresh_ms) >= interval) {
            last_refresh_ms = now;
            render_current();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
