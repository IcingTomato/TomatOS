// FT6336G Capacitive Touch Panel Driver for M5Stack PaperMono-Lite (I2C 0x38, INT=GPIO4)
// Decodes clean TAP, LONG_PRESS, and 4-way SWIPE gestures, automatically transforming coordinates
// to match active portrait (480x800) or landscape (800x480) display orientation!

#include "byok_bsp.h"

#include <stdlib.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "m5p_touch";

#define FT_REG_TD_STATUS  0x02
#define FT_REG_INTMODE    0xA4
#define SWIPE_THRESH_PX   52
#define LONG_PRESS_MS     580

static QueueHandle_t s_q = NULL;
static bool          s_inited = false;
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
        // Matches m5p_epd landscape mapping: rx_epd = ux (0..799), ry_epd = 479 - uy (0..479)
        // Portrait (rx, ry) sits at (rx_epd = ry, ry_epd = rx), so ux = ry, uy = 479 - rx
        *ox = (int16_t)ry;
        *oy = (int16_t)(479 - rx);
    }
}

static bool ft6336_read_point(int16_t *ox, int16_t *oy) {
    // Only hit I2C when INT is low OR we are actively tracking a finger down
    if (gpio_get_level(M5P_GPIO_TOUCH_INT) != 0 && !s_pressed) {
        return false;
    }
    uint8_t buf[5] = {0};
    if (m5p_i2c_read_reg(M5P_ADDR_TOUCH, FT_REG_TD_STATUS, buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    uint8_t count = buf[0] & 0x0F;
    if (count == 0 || count > 2) return false;
    uint8_t evt = (buf[1] >> 6) & 0x03;
    if (evt == 1) return false; // lift-up frame

    int rx = ((int)(buf[1] & 0x0F) << 8) | buf[2];
    int ry = ((int)(buf[3] & 0x0F) << 8) | buf[4];
    map_raw_to_logical(rx, ry, ox, oy);
    return true;
}

static void push_touch(m5p_touch_kind_t kind, int16_t x, int16_t y, int16_t sx, int16_t sy) {
    if (!s_q) return;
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

        vTaskDelay(pdMS_TO_TICKS(down ? 18 : 28));
    }
}

void m5p_touch_init(void) {
    if (s_inited) return;
    m5p_pm1_init();

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_TOUCH_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    // Put FT6336G in INT polling mode (matches M5GFX Touch_FT5x06)
    m5p_i2c_write_reg(M5P_ADDR_TOUCH, 0x00, 0x00);
    m5p_i2c_write_reg(M5P_ADDR_TOUCH, FT_REG_INTMODE, 0x00);

    s_q = xQueueCreate(16, sizeof(m5p_touch_event_t));
    s_inited = true;
    xTaskCreate(touch_task, "m5p_touch", 3072, NULL, 5, NULL);
    ESP_LOGI(TAG, "FT6336G touch initialized (INT=GPIO%d)", M5P_GPIO_TOUCH_INT);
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
