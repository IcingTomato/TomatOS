// FT6336G Capacitive Touch Panel Driver for M5Stack PaperMono-Lite (I2C 0x38, INT=GPIO4, PWR=IOE1 P13, RST=IOE1 P6)
// Decodes clean TAP, LONG_PRESS, and 4-way SWIPE gestures, automatically transforming coordinates
// to match active portrait (480x800) or landscape (800x480) display orientation!

#include "byok_bsp.h"

#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "m5p_touch";

#define FT_REG_TD_STATUS  0x02
#define FT_REG_CIPHER     0xA3
#define FT_REG_INTMODE    0xA4
#define SWIPE_THRESH_PX   52
#define LONG_PRESS_MS     580

static QueueHandle_t    s_q = NULL;
static bool             s_inited = false;
static bool             s_ft_ready = false;
static bool             s_prev_int_high = true;
static volatile bool    s_pressed = false;
static volatile int16_t s_cur_x = 0;
static volatile int16_t s_cur_y = 0;

static void map_raw_to_logical(int rx, int ry, int16_t *ox, int16_t *oy) {
    if (rx < 0) rx = 0;
    if (rx >= M5P_PORTRAIT_W) rx = M5P_PORTRAIT_W - 1;
    if (ry < 0) ry = 0;
    if (ry >= M5P_PORTRAIT_H) ry = M5P_PORTRAIT_H - 1;

    if (!m5p_lcd_is_landscape()) {
        *ox = (int16_t)rx;
        *oy = (int16_t)ry;
    } else {
        // Matches m5p_epd landscape mapping: ux = ry, uy = 479 - rx
        *ox = (int16_t)ry;
        *oy = (int16_t)(479 - rx);
    }
}

static bool ft6336_probe_init(void) {
    if (s_ft_ready) return true;
    uint8_t id[6] = {0};
    if (m5p_i2c_write_reg(M5P_ADDR_TOUCH, 0x00, 0x00) != ESP_OK) return false;
    if (m5p_i2c_read_reg(M5P_ADDR_TOUCH, FT_REG_CIPHER, id, sizeof(id)) != ESP_OK) return false;
    // Matches M5GFX Touch_FT5x06::_check_init: wait until FT6336G finishes power-on boot (VENDID != 0)!
    if (id[5] == 0) return false;
    if (m5p_i2c_write_reg(M5P_ADDR_TOUCH, FT_REG_INTMODE, 0x00) != ESP_OK) return false; // INT polling mode
    s_ft_ready = true;
    ESP_LOGI(TAG, "FT6336G online! CIPHER=0x%02X FIRM=0x%02X VEND=0x%02X INT=%d",
             id[0], id[3], id[5], gpio_get_level(M5P_GPIO_TOUCH_INT));
    return true;
}

static bool ft6336_read_point(int16_t *ox, int16_t *oy) {
    if (!s_ft_ready && !ft6336_probe_init()) {
        return false;
    }

    // Track INT edge (matches M5GFX Touch_FT5x06: re-assert INT polling mode on edge)
    bool int_high = (gpio_get_level(M5P_GPIO_TOUCH_INT) != 0);
    if (int_high != s_prev_int_high) {
        s_prev_int_high = int_high;
        m5p_i2c_write_reg(M5P_ADDR_TOUCH, FT_REG_INTMODE, 0x00);
    }
    if (int_high && !s_pressed) {
        return false;
    }

    uint8_t buf[5] = {0};
    if (m5p_i2c_read_reg(M5P_ADDR_TOUCH, FT_REG_TD_STATUS, buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    uint8_t count = buf[0] & 0x0F;
    if (count == 0 || count > 2) return false;

    int rx = ((int)(buf[1] & 0x0F) << 8) | buf[2];
    int ry = ((int)(buf[3] & 0x0F) << 8) | buf[4];
    map_raw_to_logical(rx, ry, ox, oy);
    return true;
}

static void push_touch(m5p_touch_kind_t kind, int16_t x, int16_t y, int16_t sx, int16_t sy) {
    if (!s_q) return;
    ESP_LOGI(TAG, "Touch evt=%d at (%d,%d) from (%d,%d)", (int)kind, x, y, sx, sy);
    m5p_touch_event_t ev = {
        .kind = kind,
        .x = x,
        .y = y,
        .start_x = sx,
        .start_y = sy,
    };
    xQueueSend(s_q, &ev, 0);
}

static void touch_task(void *arg) {
    (void)arg;
    bool down = false;
    int16_t sx = 0, sy = 0, lx = 0, ly = 0;
    int64_t down_ms = 0;
    int release_streak = 0;
    bool long_sent = false;

    for (;;) {
        int16_t px = 0, py = 0;
        bool hit = ft6336_read_point(&px, &py);
        int64_t now = esp_timer_get_time() / 1000LL;

        if (hit) {
            release_streak = 0;
            s_pressed = true;
            s_cur_x = px;
            s_cur_y = py;
            if (!down) {
                down = true;
                sx = lx = px;
                sy = ly = py;
                down_ms = now;
                long_sent = false;
            } else {
                lx = px;
                ly = py;
                int dx = lx - sx;
                int dy = ly - sy;
                if (!long_sent && abs(dx) < 28 && abs(dy) < 28 && (now - down_ms) >= LONG_PRESS_MS) {
                    long_sent = true;
                    push_touch(M5P_TOUCH_LONG, lx, ly, sx, sy);
                }
            }
        } else if (down) {
            release_streak++;
            if (release_streak >= 2) {
                down = false;
                s_pressed = false;
                if (!long_sent) {
                    int dx = lx - sx;
                    int dy = ly - sy;
                    if (abs(dx) >= SWIPE_THRESH_PX || abs(dy) >= SWIPE_THRESH_PX) {
                        if (abs(dx) >= abs(dy)) {
                            push_touch(dx > 0 ? M5P_TOUCH_SWIPE_RIGHT : M5P_TOUCH_SWIPE_LEFT, lx, ly, sx, sy);
                        } else {
                            push_touch(dy > 0 ? M5P_TOUCH_SWIPE_DOWN : M5P_TOUCH_SWIPE_UP, lx, ly, sx, sy);
                        }
                    } else {
                        push_touch(M5P_TOUCH_TAP, lx, ly, sx, sy);
                    }
                }
            }
        } else {
            s_pressed = false;
        }

        vTaskDelay(pdMS_TO_TICKS(down ? 16 : 24));
    }
}

void m5p_touch_init(void) {
    if (s_inited) return;
    m5p_pm1_init();

    // Ensure TOUCH_EN (IOE1 P13) is powered HIGH and cleanly reset FT6336G if needed
    m5p_ioe_pin_output(M5P_IOE_TOUCH_EN, true);
    m5p_ioe_pin_output(M5P_IOE_TOUCH_RST, true);

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_TOUCH_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    s_prev_int_high = (gpio_get_level(M5P_GPIO_TOUCH_INT) != 0);

    // Probe FT6336G with up to 10 retries (FT6336G needs ~150-250ms to finish power-on self-calibration)
    for (int i = 0; i < 12; i++) {
        if (ft6336_probe_init()) break;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    if (!s_ft_ready) {
        ESP_LOGW(TAG, "FT6336G initial probe pending (will auto-retry in touch_task)");
    }

    s_q = xQueueCreate(16, sizeof(m5p_touch_event_t));
    s_inited = true;
    xTaskCreate(touch_task, "m5p_touch", 3072, NULL, 5, NULL);
}

bool m5p_touch_poll(m5p_touch_event_t *out, uint32_t timeout_ms) {
    if (!s_q || !out) return false;
    return xQueueReceive(s_q, out, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool m5p_touch_is_pressed(int16_t *out_x, int16_t *out_y) {
    if (out_x) *out_x = s_cur_x;
    if (out_y) *out_y = s_cur_y;
    return s_pressed;
}
