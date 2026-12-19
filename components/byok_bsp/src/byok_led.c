// WS2812 RGB status LED on GPIO 14 via ESP-IDF v5 RMT TX driver (GRB order, 4 pixels)

#include "byok_bsp.h"
#include <string.h>
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "byok_led";

#define LED_RES_HZ  10000000 // 10 MHz -> 100 ns/tick
#define LED_PIXELS  4

static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_enc  = NULL;
static bool s_ready = false;

static volatile byok_led_mode_t s_mode = BYOK_LED_OFF;
static volatile uint8_t s_r = 0, s_g = 0, s_b = 0;

static volatile uint8_t s_fl_r = 0, s_fl_g = 0, s_fl_b = 0;
static volatile int     s_fl_ms = 0;

static void led_write_raw(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_ready) return;
    uint8_t buf[LED_PIXELS * 3];
    for (int i = 0; i < LED_PIXELS; i++) {
        buf[i * 3 + 0] = g;
        buf[i * 3 + 1] = r;
        buf[i * 3 + 2] = b;
    }
    rmt_transmit_config_t tx_cfg = {.loop_count = 0};
    if (rmt_transmit(s_chan, s_enc, buf, sizeof(buf), &tx_cfg) == ESP_OK) {
        rmt_tx_wait_all_done(s_chan, 50);
    }
}

static void hsv_wheel(int pos, uint8_t *r, uint8_t *g, uint8_t *b) {
    pos &= 255;
    if (pos < 85) {
        *r = (uint8_t)(255 - pos * 3); *g = (uint8_t)(pos * 3); *b = 0;
    } else if (pos < 170) {
        pos -= 85;
        *r = 0; *g = (uint8_t)(255 - pos * 3); *b = (uint8_t)(pos * 3);
    } else {
        pos -= 170;
        *r = (uint8_t)(pos * 3); *g = 0; *b = (uint8_t)(255 - pos * 3);
    }
}

static void led_task(void *arg) {
    (void)arg;
    int phase = 0;
    for (;;) {
        if (s_fl_ms > 0) {
            led_write_raw(s_fl_r, s_fl_g, s_fl_b);
            s_fl_ms -= 40;
        } else {
            byok_led_mode_t m = s_mode;
            uint8_t r = s_r, g = s_g, b = s_b;
            if (m == BYOK_LED_OFF) {
                led_write_raw(0, 0, 0);
            } else if (m == BYOK_LED_SOLID) {
                led_write_raw(r, g, b);
            } else if (m == BYOK_LED_BLINK) {
                bool on = ((phase / 320) & 1) == 0;
                led_write_raw(on ? r : 0, on ? g : 0, on ? b : 0);
            } else if (m == BYOK_LED_BREATHE) {
                int t = phase % 2000;
                int f = (t < 1000) ? (t * 255) / 1000 : ((2000 - t) * 255) / 1000;
                led_write_raw((uint8_t)((r * f) / 255), (uint8_t)((g * f) / 255), (uint8_t)((b * f) / 255));
            } else if (m == BYOK_LED_RAINBOW) {
                uint8_t rr, gg, bb;
                hsv_wheel(phase / 12, &rr, &gg, &bb);
                int maxb = r ? r : 36;
                led_write_raw((uint8_t)((rr * maxb) / 255), (uint8_t)((gg * maxb) / 255), (uint8_t)((bb * maxb) / 255));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(40));
        phase += 40;
    }
}

bool byok_led_init(void) {
    if (s_ready) return true;
    rmt_tx_channel_config_t cfg = {
        .gpio_num = BYOK_GPIO_WS2812,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RES_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
    };
    if (rmt_new_tx_channel(&cfg, &s_chan) != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_tx_channel failed");
        return false;
    }
    rmt_bytes_encoder_config_t enc_cfg = {
        .bit0 = {.level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 5},
        .flags.msb_first = 1,
    };
    if (rmt_new_bytes_encoder(&enc_cfg, &s_enc) != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_bytes_encoder failed");
        return false;
    }
    if (rmt_enable(s_chan) != ESP_OK) return false;
    s_ready = true;
    led_write_raw(0, 28, 12);
    vTaskDelay(pdMS_TO_TICKS(120));
    led_write_raw(0, 0, 0);
    xTaskCreate(led_task, "byok_led", 2560, NULL, 3, NULL);
    return true;
}

void byok_led_set(byok_led_mode_t mode, uint8_t r, uint8_t g, uint8_t b) {
    s_mode = mode;
    s_r = r;
    s_g = g;
    s_b = b;
}

void byok_led_flash(uint8_t r, uint8_t g, uint8_t b, int duration_ms) {
    s_fl_r = r;
    s_fl_g = g;
    s_fl_b = b;
    s_fl_ms = duration_ms;
}
