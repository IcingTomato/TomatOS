#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BYOK_LED_OFF = 0,
    BYOK_LED_SOLID,
    BYOK_LED_BREATHE,
    BYOK_LED_BLINK,
    BYOK_LED_RAINBOW,
} byok_led_mode_t;

bool byok_led_init(void);
void byok_led_set(byok_led_mode_t mode, uint8_t r, uint8_t g, uint8_t b);
void byok_led_flash(uint8_t r, uint8_t g, uint8_t b, int duration_ms);
