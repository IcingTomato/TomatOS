// M5Stack PaperMono-Lite RGB Status LED Driver
// Red = M5PM1 LED_EN (digital), Green = M5IOE1 P8 (PWM_CH2), Blue = M5IOE1 P9 (PWM_CH1)

#include "byok_bsp.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static bool s_ready = false;
static volatile byok_led_mode_t s_mode = BYOK_LED_OFF;
static volatile uint8_t s_r = 0, s_g = 0, s_b = 0;
static volatile uint8_t s_fl_r = 0, s_fl_g = 0, s_fl_b = 0;
static volatile int     s_fl_ms = 0;
static uint8_t s_last_r = 255, s_last_g = 255, s_last_b = 255;

static void apply_rgb(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_ready) return;
    uint8_t r_on = (r >= 8) ? 1 : 0;
    uint8_t g_pct = (uint8_t)((g * 100u) / 255u);
    uint8_t b_pct = (uint8_t)((b * 100u) / 255u);
    if (r_on == s_last_r && g_pct == s_last_g && b_pct == s_last_b) return;
    s_last_r = r_on;
    s_last_g = g_pct;
    s_last_b = b_pct;
    m5p_pm1_set_red_led(r_on != 0);
    m5p_ioe_pwm_set(1, g_pct); // PWM_CH2 = Green
    m5p_ioe_pwm_set(0, b_pct); // PWM_CH1 = Blue
}

static void led_task(void *arg) {
    (void)arg;
    int phase = 0;
    for (;;) {
        if (s_fl_ms > 0) {
            apply_rgb(s_fl_r, s_fl_g, s_fl_b);
            s_fl_ms -= 80;
        } else {
            byok_led_mode_t m = s_mode;
            uint8_t r = s_r, g = s_g, b = s_b;
            if (m == BYOK_LED_OFF) {
                apply_rgb(0, 0, 0);
            } else if (m == BYOK_LED_SOLID) {
                apply_rgb(r, g, b);
            } else if (m == BYOK_LED_BLINK) {
                bool on = ((phase / 320) & 1) == 0;
                apply_rgb(on ? r : 0, on ? g : 0, on ? b : 0);
            } else {
                // Keep I2C traffic calm on E-Ink: gentle slow glow instead of rapid PWM spam
                int t = phase % 2400;
                int f = (t < 1200) ? (t * 255) / 1200 : ((2400 - t) * 255) / 1200;
                apply_rgb(0, (uint8_t)((g * f) / 255), (uint8_t)((b * f) / 255));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(80));
        phase += 80;
    }
}

bool byok_led_init(void) {
    if (s_ready) return true;
    m5p_pm1_init();
    s_ready = true;
    apply_rgb(0, 0, 0);
    xTaskCreate(led_task, "m5p_led", 2560, NULL, 3, NULL);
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
