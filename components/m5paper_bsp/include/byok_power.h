#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    BYOK_CHG_DISCHARGE = 0,
    BYOK_CHG_CHARGING,
    BYOK_CHG_FULL,
} byok_charge_state_t;

// Must be called FIRST at boot to latch GPIO 42 LOW and hold LCD control lines LOW.
void byok_power_latch_on(void);

// Backlight PWM (0..100%)
void byok_backlight_set(int pct);
int  byok_backlight_get(void);
int  byok_backlight_cycle(void);

// Battery & charger state
int  byok_power_battery_mv(void);
int  byok_power_battery_pct(void);
byok_charge_state_t byok_power_charge_state(void);

// Persist / restore backlight, contrast, LCD bias & radio toggles in NVS
void byok_settings_load(int *backlight_pct, uint8_t *contrast);
void byok_settings_save(int backlight_pct, uint8_t contrast);
uint8_t byok_settings_load_bias(void);
void byok_settings_save_bias(uint8_t bias_idx);
bool byok_settings_load_wifi_enabled(void);
void byok_settings_save_wifi_enabled(bool enabled);
bool byok_settings_load_bt_enabled(void);
void byok_settings_save_bt_enabled(bool enabled);
bool byok_settings_load_dark_mode(void);
void byok_settings_save_dark_mode(bool dark);

// Power off cleanly (on USB power, restarts instead)
void byok_power_off(void);

// Reboot directly into ESP32-S3 ROM download mode
void byok_enter_download_mode(void);
