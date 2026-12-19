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

#define BYOK_BATT_DIV_RATIO 1.515f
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
    if (s1 == 0) return BYOK_CHG_CHARGING;
    if (s2 == 0) return BYOK_CHG_FULL;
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

int byok_power_battery_mv(void) {
    if (!s_adc_ready) batt_adc_init();
    if (!s_adc) return -1;
    long sum = 0;
    int n = 0;
    for (int i = 0; i < 32; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw) == ESP_OK) {
            sum += raw;
            n++;
        }
    }
    if (!n) return -1;
    int raw_avg = (int)(sum / n);
    int pin_mv = 0;
    if (s_adc_cali_ok) {
        adc_cali_raw_to_voltage(s_adc_cali, raw_avg, &pin_mv);
    } else {
        pin_mv = (raw_avg * 3100) / 4095;
    }
    return (int)(pin_mv * BYOK_BATT_DIV_RATIO);
}

int byok_power_battery_pct(void) {
    int mv = byok_power_battery_mv();
    if (mv < 0) return -1;
    static const int lut[][2] = {
        {4200, 100}, {4100, 90}, {4000, 80}, {3900, 70}, {3800, 60},
        {3700, 45},  {3600, 30}, {3500, 15}, {3400, 5},  {3300, 0},
    };
    const int N = (int)(sizeof(lut) / sizeof(lut[0]));
    if (mv >= lut[0][0]) return 100;
    if (mv <= lut[N - 1][0]) return 0;
    for (int i = 0; i < N - 1; i++) {
        int hi = lut[i][0], lo = lut[i + 1][0];
        if (mv <= hi && mv >= lo) {
            return lut[i + 1][1] + (mv - lo) * (lut[i][1] - lut[i + 1][1]) / (hi - lo);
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
