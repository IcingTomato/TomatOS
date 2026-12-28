// M5Stack PaperMono-Lite Power, Frontlight (M5PM1 PWM0), Battery SOC & NVS Settings Driver
// Implements the full TomatOS byok_power.h API on top of M5PM1 (0x6E) + M5IOE1 (0x4F).

#include "byok_bsp.h"

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/rtc_cntl_reg.h"

static const char *TAG = "m5p_power";

#define CFG_NVS_NS "byok_cfg"

static int s_bl_pct = 20;
static const int s_bl_levels[] = {0, 10, 25, 50, 75, 100};

// Official M5PaperMono LiPo OCV -> SOC lookup table (3100..4200 mV, 4 mV/step)
static const uint8_t s_soc_tbl[276] = {
    0,  0,  0,  0,  0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,   0,   0,   0,   0,   0,   0,   0,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
    1,  1,  1,  1,  1,  1,   1,   1,   1,   1,   2,   2,   2,   2,   2,   2,   2,  2,  2,  2,  2,  2,  3,  3,  3,  3,
    3,  3,  3,  4,  4,  4,   4,   4,   5,   5,   6,   6,   7,   8,   10,  12,  12, 13, 13, 14, 15, 15, 16, 17, 17, 18,
    19, 20, 21, 23, 24, 25,  26,  28,  29,  31,  33,  35,  37,  39,  40,  42,  43, 45, 46, 48, 49, 51, 52, 53, 54, 55,
    56, 57, 57, 58, 58, 59,  60,  60,  61,  61,  62,  63,  63,  64,  64,  65,  66, 66, 67, 68, 68, 69, 70, 70, 71, 71,
    72, 73, 73, 74, 75, 75,  76,  76,  77,  78,  78,  79,  79,  80,  80,  81,  82, 82, 83, 83, 84, 84, 84, 85, 85, 86,
    86, 87, 87, 88, 88, 89,  89,  90,  90,  91,  91,  92,  92,  93,  93,  93,  94, 94, 95, 95, 96, 96, 96, 97, 97, 98,
    98, 98, 99, 99, 99, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100,
};

void byok_power_latch_on(void) {
    m5p_pm1_init();
}

void byok_backlight_set(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_bl_pct = pct;
    m5p_pm1_set_frontlight((uint8_t)pct);
}

int byok_backlight_get(void) {
    return s_bl_pct;
}

int byok_backlight_cycle(void) {
    int n = (int)(sizeof(s_bl_levels) / sizeof(s_bl_levels[0]));
    int next_idx = 0;
    for (int i = 0; i < n; i++) {
        if (s_bl_levels[i] > s_bl_pct) {
            next_idx = i;
            break;
        }
    }
    byok_backlight_set(s_bl_levels[next_idx]);
    return s_bl_pct;
}

byok_charge_state_t byok_power_charge_state(void) {
    int vin = m5p_pm1_read_vin_mv();
    int vbat = m5p_pm1_read_vbat_mv();
    if (vin >= 4200) {
        if (vbat >= 4170) return BYOK_CHG_FULL;
        return BYOK_CHG_CHARGING;
    }
    return BYOK_CHG_DISCHARGE;
}

int byok_power_battery_mv(void) {
    int best = -1;
    // Peak of 4 quick reads avoids transient Wi-Fi/EPD sag
    for (int i = 0; i < 4; i++) {
        int mv = m5p_pm1_read_vbat_mv();
        if (mv > best) best = mv;
    }
    return best;
}

int byok_power_battery_pct(void) {
    int mv = byok_power_battery_mv();
    if (mv <= 0) return -1;
    int idx = (mv - 3100 + 2) / 4;
    if (idx < 0) idx = 0;
    if (idx >= 276) idx = 275;
    return (int)s_soc_tbl[idx];
}

void byok_settings_load(int *backlight_pct, uint8_t *contrast) {
    int bl = 20; // Gentle frontlight default for reflective E-Ink
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t v_bl = bl;
        uint8_t v_ct = ct;
        if (nvs_get_i32(h, "bl2", &v_bl) == ESP_OK && v_bl >= 0 && v_bl <= 100) bl = (int)v_bl;
        if (nvs_get_u8(h, "ct2", &v_ct) == ESP_OK && v_ct >= 0x10 && v_ct <= 0xF8) ct = v_ct;
        nvs_close(h);
    }
    if (backlight_pct) *backlight_pct = bl;
    if (contrast) *contrast = ct;
}

void byok_settings_save(int backlight_pct, uint8_t contrast) {
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "bl2", (int32_t)backlight_pct);
        nvs_set_u8(h, "ct2", contrast);
        nvs_commit(h);
        nvs_close(h);
    }
}

uint8_t byok_settings_load_bias(void) {
    uint8_t b = 0; // Auto10 default on PaperMono-Lite
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "br2", &v) == ESP_OK && v <= 3) b = v;
        nvs_close(h);
    }
    return b;
}

void byok_settings_save_bias(uint8_t bias_idx) {
    if (bias_idx > 3) bias_idx = 0;
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "br2", bias_idx);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool byok_settings_load_wifi_enabled(void) {
    uint8_t v = 1;
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "wf_en", &v);
        nvs_close(h);
    }
    return v != 0;
}

void byok_settings_save_wifi_enabled(bool enabled) {
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "wf_en", enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool byok_settings_load_bt_enabled(void) {
    uint8_t v = 1;
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "bt_en", &v);
        nvs_close(h);
    }
    return v != 0;
}

void byok_settings_save_bt_enabled(bool enabled) {
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "bt_en", enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool byok_settings_load_dark_mode(void) {
    // Paper-white light theme is the signature default on E-Ink!
    uint8_t v = 0;
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "dark_epd", &v);
        nvs_close(h);
    }
    return v != 0;
}

void byok_settings_save_dark_mode(bool dark) {
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "dark_epd", dark ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

void byok_power_off(void) {
    ESP_LOGW(TAG, "Powering off PaperMono-Lite via M5PM1...");
    byok_led_set(BYOK_LED_OFF, 0, 0, 0);
    byok_backlight_set(0);

    // Paint clean sleep wallpaper before cutting rails (E-Ink keeps it at 0 uA!)
    byok_lcd_set_dark_mode(false);
    byok_lcd_clear(true);
    int cx = BYOK_LCD_W / 2;
    int cy = BYOK_LCD_H / 2;
    byok_gfx_str7x12_s(cx - 105, cy - 36, "TomatOS", 3, false);
    byok_gfx_str_ui_s(cx - 88, cy + 16, "POWERED OFF", 2, false);
    byok_gfx_str_ui_s(cx - 118, cy + 44, "CLICK POWER TO WAKE", 2, false);
    m5p_lcd_flush_full();

    byok_sd_unmount();
    m5p_pm1_shutdown();
    // If USB power keeps system alive, stay cleanly idle or restart on tap
    esp_restart();
}

void byok_enter_download_mode(void) {
    ESP_LOGW(TAG, "Entering ESP32-S3 ROM download mode...");
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}
