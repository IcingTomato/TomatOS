#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BYOK_BTN_POWER = 0,
    BYOK_BTN_EXECUTE,
    BYOK_BTN_LIGHT,
    BYOK_BTN_UP,
    BYOK_BTN_DOWN,
    BYOK_BTN_COUNT,
} byok_btn_id_t;

typedef enum {
    BYOK_BTN_EVT_NONE = 0,
    BYOK_BTN_EVT_PRESS,   // Short press (on release) or immediate for UP/DOWN
    BYOK_BTN_EVT_REPEAT,  // Key repeat while holding UP/DOWN
    BYOK_BTN_EVT_LONG,    // Long press (>= 700ms)
    BYOK_BTN_EVT_COMBO_LAUNCHER, // LIGHT + EXECUTE held together -> return to launcher!
} byok_btn_evt_kind_t;

typedef struct {
    byok_btn_id_t id;
    byok_btn_evt_kind_t kind;
} byok_btn_event_t;

void byok_buttons_init(void);
bool byok_buttons_poll(byok_btn_event_t *out, uint32_t timeout_ms);
bool byok_btn_is_down(byok_btn_id_t id);
