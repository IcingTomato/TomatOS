#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BYOK_OS_VERSION "2.0.0-Paper"

#include "m5p_pins.h"
#include "m5p_i2c.h"
#include "m5p_touch.h"

// Unified keyboard event for BLE HID & USB Serial console
typedef enum {
    BYOK_KEY_NONE = 0,
    BYOK_KEY_CHAR,
    BYOK_KEY_ENTER,
    BYOK_KEY_BKSP,
    BYOK_KEY_TAB,
    BYOK_KEY_ESC,
    BYOK_KEY_UP,
    BYOK_KEY_DOWN,
    BYOK_KEY_LEFT,
    BYOK_KEY_RIGHT,
    BYOK_KEY_HOME,
    BYOK_KEY_END,
    BYOK_KEY_PGUP,
    BYOK_KEY_PGDN,
    BYOK_KEY_DEL,
    BYOK_KEY_INS,
    BYOK_KEY_F1,
    BYOK_KEY_F2,
    BYOK_KEY_F3,
    BYOK_KEY_F4,
    BYOK_KEY_F5,
    BYOK_KEY_F6,
    BYOK_KEY_F7,
    BYOK_KEY_F8,
    BYOK_KEY_F9,
    BYOK_KEY_F10,
    BYOK_KEY_F11,
    BYOK_KEY_F12,
    BYOK_KEY_EVT_BT_CONNECTED,
    BYOK_KEY_EVT_BT_DISCONNECTED,
} byok_key_kind_t;

typedef struct {
    byok_key_kind_t kind;
    char ch;
    bool ctrl;
    bool alt;
    bool shift;
} byok_key_t;

#include "byok_power.h"
#include "byok_lcd.h"
#include "byok_gfx.h"
#include "byok_buttons.h"
#include "byok_led.h"
#include "byok_sd.h"
#include "byok_ota.h"
#include "byok_wifi.h"
#include "byok_ble_kb.h"
#include "byok_usb_serial.h"
