#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    M5P_TOUCH_NONE = 0,
    M5P_TOUCH_TAP,
    M5P_TOUCH_LONG,
    M5P_TOUCH_SWIPE_LEFT,
    M5P_TOUCH_SWIPE_RIGHT,
    M5P_TOUCH_SWIPE_UP,
    M5P_TOUCH_SWIPE_DOWN,
} m5p_touch_kind_t;

typedef struct {
    m5p_touch_kind_t kind;
    int16_t x;        // Logical portrait/landscape x (0..w-1)
    int16_t y;        // Logical portrait/landscape y (0..h-1)
    int16_t start_x;
    int16_t start_y;
} m5p_touch_event_t;

void m5p_touch_init(void);
bool m5p_touch_poll(m5p_touch_event_t *out, uint32_t timeout_ms);
bool m5p_touch_is_pressed(int16_t *out_x, int16_t *out_y);
