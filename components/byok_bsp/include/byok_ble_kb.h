#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "byok_bsp.h"

// HID usage translation (also usable standalone)
bool byok_keymap_from_hid(uint8_t modifiers, uint8_t usage, byok_key_t *out);

// BLE HID Keyboard Host (NimBLE + esp_hidh, bonds persisted in NVS across Launcher & SD Apps!)
esp_err_t   byok_ble_kb_init(QueueHandle_t key_q);
esp_err_t   byok_ble_kb_enable(QueueHandle_t key_q);
void        byok_ble_kb_disable(void);
bool        byok_ble_kb_is_enabled(void);
int         byok_ble_kb_scan(int seconds);
const char *byok_ble_kb_scan_name(int index);
esp_err_t   byok_ble_kb_connect_index(int index);
void        byok_ble_kb_autoreconnect(void);
bool        byok_ble_kb_has_saved(char *name_buf, size_t name_len);
void        byok_ble_kb_forget_saved(void);
bool        byok_ble_kb_is_connected(void);
const char *byok_ble_kb_connected_name(void);
void        byok_ble_kb_set_wifi_priority(bool prefer_wifi);
