// BYOK Power, Backlight, Battery & NVS Settings driver
// Hardware GPIO assignments based on BYOK B01 (referenced from MIT-licensed OYOBYOK docs).

#include "byok_bsp.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/rtc_cntl_reg.h"

static const char *TAG = "byok_power";

// Exact BYOK B01 resistor divider & offset calibration (matched to stock factory.bin):
//   v_batt = (v_pin + 0.02f) * (5.0f / 3.0f) + 0.02f
#define BYOK_BATT_DIV_RATIO   1.6666666f
#define BYOK_BATT_PIN_OFFSET  0.02f
#define BYOK_BATT_OUT_OFFSET  0.02f
#define CFG_NVS_NS "byok_cfg"

static bool s_bl_ready = false;
static int  s_bl_pct   = 50;
static const int s_bl_levels[] = {0, 5, 20, 50, 80, 100};

static bool s_chg_ready = false;
static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_adc_cali = NULL;
static bool s_adc_ready = false;
static bool s_adc_cali_ok = false;

void byok_power_latch_on(void) {
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BYOK_GPIO_PWR_LATCH) |
                        (1ULL << BYOK_GPIO_LCD_AUX)   |
                        (1ULL << BYOK_GPIO_LCD_EN)    |
                        (1ULL << BYOK_GPIO_LCD_A0)    |
                        (1ULL << BYOK_GPIO_LCD_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(BYOK_GPIO_PWR_LATCH, 0);
    gpio_set_level(BYOK_GPIO_LCD_RST,   0);
    gpio_set_level(BYOK_GPIO_LCD_A0,    0);
    gpio_set_level(BYOK_GPIO_LCD_EN,    0);
    gpio_set_level(BYOK_GPIO_LCD_AUX,   0);
}

void byok_backlight_set(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (!s_bl_ready) {
        ledc_timer_config_t t = {
            .speed_mode      = LEDC_LOW_SPEED_MODE,
            .duty_resolution = LEDC_TIMER_13_BIT,
            .timer_num       = LEDC_TIMER_0,
            .freq_hz         = 5000,
            .clk_cfg         = LEDC_AUTO_CLK,
        };
        ledc_timer_config(&t);
        ledc_channel_config_t c = {
            .gpio_num   = BYOK_GPIO_BACKLIGHT,
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel    = LEDC_CHANNEL_0,
            .timer_sel  = LEDC_TIMER_0,
            .duty       = 0,
            .hpoint     = 0,
        };
        ledc_channel_config(&c);
        s_bl_ready = true;
    }
    s_bl_pct = pct;
    uint32_t duty = (uint32_t)((8191 * pct) / 100);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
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
    if (!s_chg_ready) {
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << BYOK_GPIO_CHG_STAT1) | (1ULL << BYOK_GPIO_CHG_STAT2),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        s_chg_ready = true;
    }
    int s1 = gpio_get_level(BYOK_GPIO_CHG_STAT1);
    int s2 = gpio_get_level(BYOK_GPIO_CHG_STAT2);
    if (s1 == 0 && s2 == 1) return BYOK_CHG_CHARGING;
    if (s1 == 1 && s2 == 0) return BYOK_CHG_FULL;
    return BYOK_CHG_DISCHARGE;
}

static void batt_adc_init(void) {
    adc_oneshot_unit_init_cfg_t u = {.unit_id = ADC_UNIT_1};
    if (adc_oneshot_new_unit(&u, &s_adc) != ESP_OK) return;
    adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    adc_oneshot_config_channel(s_adc, ADC_CHANNEL_0, &cc);
    adc_cali_curve_fitting_config_t cal = {
        .unit_id  = ADC_UNIT_1,
        .chan     = ADC_CHANNEL_0,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    s_adc_cali_ok = (adc_cali_create_scheme_curve_fitting(&cal, &s_adc_cali) == ESP_OK);
    s_adc_ready = true;
}

static float s_v_ring[5] = {0};
static int   s_v_idx = 0;
static float s_v_avg = 0.0f;
static bool  s_v_inited = false;
static int   s_sag_streak = 0;
static byok_charge_state_t s_last_chg = BYOK_CHG_DISCHARGE;

int byok_power_battery_mv(void) {
    if (!s_adc_ready) batt_adc_init();
    if (!s_adc) return -1;

    // Clear filter immediately when coming off USB charger (matches stock power_app.cpp)
    byok_charge_state_t chg = byok_power_charge_state();
    if (s_last_chg != BYOK_CHG_DISCHARGE && chg == BYOK_CHG_DISCHARGE) {
        s_v_inited = false;
    }
    s_last_chg = chg;

    // 64-sample average with stock BYOK outlier trimming (>10% spread drops min/max)
    long sum = 0;
    int min_raw = 0x7fffffff;
    int max_raw = 0;
    int n = 0;
    for (int i = 0; i < 64; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw) == ESP_OK) {
            sum += raw;
            if (raw < min_raw) min_raw = raw;
            if (raw > max_raw) max_raw = raw;
            n++;
        }
        if ((i & 15) == 15) taskYIELD();
    }
    if (!n) return -1;

    int raw_avg = (int)(sum / n);
    if (n > 4 && (max_raw - min_raw) * 10 > raw_avg) {
        raw_avg = (int)((sum - min_raw - max_raw) / (n - 2));
    }

    int pin_mv = 0;
    if (s_adc_cali_ok) {
        adc_cali_raw_to_voltage(s_adc_cali, raw_avg, &pin_mv);
    } else {
        pin_mv = (raw_avg * 3100) / 4095;
    }

    float v_pin = (float)pin_mv / 1000.0f;
    float v_batt = (v_pin + BYOK_BATT_PIN_OFFSET) * BYOK_BATT_DIV_RATIO + BYOK_BATT_OUT_OFFSET;

    if (!s_v_inited) {
        for (int i = 0; i < 5; i++) s_v_ring[i] = v_batt;
        s_v_avg = v_batt;
        s_v_idx = 0;
        s_sag_streak = 0;
        s_v_inited = true;
    } else {
        float drop = s_v_avg - v_batt;
        if (drop >= 0.05f && s_sag_streak < 2) {
            // Reject brief Wi-Fi/BLE TX current-burst voltage sags
            s_sag_streak++;
        } else if (drop >= 0.15f || -drop >= 0.12f) {
            // Real step change (e.g. USB charger plugged/unplugged): adapt immediately
            for (int i = 0; i < 5; i++) s_v_ring[i] = v_batt;
            s_v_avg = v_batt;
            s_v_idx = 0;
            s_sag_streak = 0;
        } else {
            s_sag_streak = 0;
            s_v_ring[s_v_idx] = v_batt;
            s_v_idx = (s_v_idx + 1) % 5;
            float acc = 0.0f;
            for (int i = 0; i < 5; i++) acc += s_v_ring[i];
            s_v_avg = acc / 5.0f;
        }
    }

    return (int)(s_v_avg * 1000.0f + 0.5f);
}

int byok_power_battery_pct(void) {
    byok_charge_state_t chg = byok_power_charge_state();
    int mv = byok_power_battery_mv();
    if (chg == BYOK_CHG_FULL) return 100;
    // On BYOK B01, GPIO1 senses the power-path VSYS rail (~4.65V when USB-C is
    // connected), so true LiPo SOC cannot be read while actively charging.
    if (chg == BYOK_CHG_CHARGING && mv > 4300) return -1;
    if (mv < 0) return -1;

    // Exact 21-point BYOK B01 LiPo discharge LUT (matched to stock factory.bin)
    static const int lut[][2] = {
        {4160, 100}, {4100, 95}, {4050, 90}, {4010, 85}, {4000, 80},
        {3910,  75}, {3890, 70}, {3850, 65}, {3840, 60}, {3810, 55},
        {3780,  50}, {3760, 45}, {3740, 40}, {3720, 35}, {3690, 30},
        {3680,  25}, {3660, 20}, {3640, 15}, {3590, 10}, {3390,  5},
        {3000,   0},
    };
    const int N = (int)(sizeof(lut) / sizeof(lut[0]));
    if (mv >= lut[0][0]) return 100;
    if (mv <= lut[N - 1][0]) return 0;
    for (int i = 0; i < N - 1; i++) {
        int hi = lut[i][0], lo = lut[i + 1][0];
        if (mv <= hi && mv >= lo) {
            int num = (mv - lo) * (lut[i][1] - lut[i + 1][1]);
            int den = hi - lo;
            return lut[i + 1][1] + (num + den / 2) / den;
        }
    }
    return 0;
}

void byok_settings_load(int *backlight_pct, uint8_t *contrast) {
    int bl = 50;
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
    uint8_t b = 1; // 1/10 default (exact stock 0xE9)
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 1;
        if (nvs_get_u8(h, "br2", &v) == ESP_OK && v <= 3) b = v;
        nvs_close(h);
    }
    return b;
}

void byok_settings_save_bias(uint8_t bias_idx) {
    if (bias_idx > 3) bias_idx = 1;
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
    uint8_t v = 1; // Default ON (authentic WP7 Dark Mode) on metro-ui branch
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "dark_ui", &v);
        nvs_close(h);
    }
    return v != 0;
}

void byok_settings_save_dark_mode(bool dark) {
    nvs_handle_t h;
    if (nvs_open(CFG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "dark_ui", dark ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

void byok_power_off(void) {
    ESP_LOGW(TAG, "Powering off...");
    byok_led_set(BYOK_LED_OFF, 0, 0, 0);
    for (int i = 0; i < 2; i++) {
        byok_lcd_clear(true);
        byok_lcd_flush();
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    byok_backlight_set(0);
    gpio_set_level(BYOK_GPIO_PWR_LATCH, 1);
    vTaskDelay(pdMS_TO_TICKS(600));
    // If still running, USB is supplying power; restart cleanly.
    esp_restart();
}

void byok_enter_download_mode(void) {
    ESP_LOGW(TAG, "Entering ESP32-S3 ROM download mode...");
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}
