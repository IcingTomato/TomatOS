#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BYOK_OS_VERSION "1.0.0"

// Verified BYOK B01 GPIO Pin Map
#define BYOK_GPIO_BATT_ADC      1
#define BYOK_GPIO_BACKLIGHT     2
#define BYOK_GPIO_SD_CMD        3
#define BYOK_GPIO_SD_D0         4
#define BYOK_GPIO_SD_CLK        5
#define BYOK_GPIO_BTN_POWER     6
#define BYOK_GPIO_BTN_DOWN      7
#define BYOK_GPIO_LCD_SCL       10
#define BYOK_GPIO_BTN_LIGHT     11
#define BYOK_GPIO_CHG_STAT1     12
#define BYOK_GPIO_CHG_STAT2     13
#define BYOK_GPIO_WS2812        14
#define BYOK_GPIO_BTN_UP        15
#define BYOK_GPIO_BTN_EXECUTE   16
#define BYOK_GPIO_LCD_RST       17
#define BYOK_GPIO_LCD_SDA       18
#define BYOK_GPIO_LCD_A0        35
#define BYOK_GPIO_LCD_AUX       39
#define BYOK_GPIO_PWR_LATCH     42
#define BYOK_GPIO_LCD_EN        47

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
    // Async status control events posted into key queue
    BYOK_KEY_EVT_BT_CONNECTED,
    BYOK_KEY_EVT_BT_DISCONNECTED,
} byok_key_kind_t;

typedef struct {
    byok_key_kind_t kind;
    char ch;       // ASCII char (or 0x01..0x1F for Ctrl+A..Z) when kind == BYOK_KEY_CHAR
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
