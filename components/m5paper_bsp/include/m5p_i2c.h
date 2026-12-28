#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Low-level thread-safe Internal I2C Bus + M5PM1 (0x6E) + M5IOE1 (0x4F) driver
// Runs in pure ESP-IDF C using driver/i2c_master.h (zero Arduino/M5Unified overhead).

esp_err_t m5p_i2c_init(void);

// Generic thread-safe I2C register helpers on M5P_I2C_PORT (GPIO 47/48)
esp_err_t m5p_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val);
esp_err_t m5p_i2c_write_buf(uint8_t addr, const uint8_t *buf, size_t len);
esp_err_t m5p_i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *out, size_t len);
esp_err_t m5p_i2c_bit_on(uint8_t addr, uint8_t reg, uint8_t mask);
esp_err_t m5p_i2c_bit_off(uint8_t addr, uint8_t reg, uint8_t mask);

// M5IOE1 (0x4F) 0-based pin control (pin 0..13 = P1..P14)
esp_err_t m5p_ioe_pin_output(uint8_t pin, bool level);
esp_err_t m5p_ioe_pin_input(uint8_t pin, bool pull_up);
esp_err_t m5p_ioe_write(uint8_t pin, bool level);
bool      m5p_ioe_read(uint8_t pin, bool *ok);
esp_err_t m5p_ioe_pwm_init(uint16_t freq_hz);
esp_err_t m5p_ioe_pwm_set(uint8_t ch, uint8_t pct); // ch: 0=PWM1(P9/Blue), 1=PWM2(P8/Green)

// M5PM1 (0x6E) power management & frontlight PWM0
esp_err_t m5p_pm1_init(void);
esp_err_t m5p_pm1_set_frontlight(uint8_t pct); // 0..100%
esp_err_t m5p_pm1_set_red_led(bool on);
int       m5p_pm1_read_vbat_mv(void);
int       m5p_pm1_read_vin_mv(void);
void      m5p_pm1_shutdown(void);
void      m5p_pm1_reboot(void);
void      m5p_pm1_download_mode(void);
