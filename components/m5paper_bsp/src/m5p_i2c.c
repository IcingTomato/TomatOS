// M5Stack PaperMono-Lite Internal I2C Bus + M5PM1 (0x6E) + M5IOE1 (0x4F) Driver
// Pure ESP-IDF v5.3 driver/i2c_master.h implementation (thread-safe, zero Arduino bloat).

#include "byok_bsp.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "m5p_i2c";

// M5PM1 registers (0x6E)
#define PM1_REG_PWR_CFG     0x06
#define PM1_REG_I2C_CFG     0x09
#define PM1_REG_WDT_CNT     0x0A
#define PM1_REG_SYS_CMD     0x0C
#define PM1_REG_GPIO_DRV    0x13
#define PM1_REG_GPIO_FUNC0  0x16
#define PM1_REG_VBAT_L      0x22
#define PM1_REG_VIN_L       0x24
#define PM1_REG_PWM0_L      0x30
#define PM1_REG_PWM0_HC     0x31
#define PM1_REG_PWM_FREQ_L  0x34

// M5IOE1 registers (0x4F)
#define IOE_REG_MODE_L      0x03
#define IOE_REG_MODE_H      0x04
#define IOE_REG_OUT_L       0x05
#define IOE_REG_OUT_H       0x06
#define IOE_REG_IN_L        0x07
#define IOE_REG_IN_H        0x08
#define IOE_REG_PU_L        0x09
#define IOE_REG_PU_H        0x0A
#define IOE_REG_PD_L        0x0B
#define IOE_REG_PD_H        0x0C
#define IOE_REG_DRV_L       0x13
#define IOE_REG_DRV_H       0x14
#define IOE_REG_PWM1_L      0x1B
#define IOE_REG_PWM1_H      0x1C
#define IOE_REG_PWM2_L      0x1D
#define IOE_REG_PWM2_H      0x1E
#define IOE_REG_I2C_CFG     0x23
#define IOE_REG_PWM_FREQ_L  0x25

static i2c_master_bus_handle_t s_bus   = NULL;
static i2c_master_dev_handle_t s_pm1   = NULL;
static i2c_master_dev_handle_t s_ioe1  = NULL;
static i2c_master_dev_handle_t s_touch = NULL;
static i2c_master_dev_handle_t s_rtc   = NULL;
static SemaphoreHandle_t       s_lock  = NULL;
static bool                    s_inited = false;
static bool                    s_pm1_ready = false;

static i2c_master_dev_handle_t dev_for_addr(uint8_t addr) {
    if (addr == M5P_ADDR_PM1)   return s_pm1;
    if (addr == M5P_ADDR_IOE1)  return s_ioe1;
    if (addr == M5P_ADDR_TOUCH) return s_touch;
    if (addr == M5P_ADDR_RTC)   return s_rtc;
    return NULL;
}

esp_err_t m5p_i2c_init(void) {
    if (s_inited) return ESP_OK;
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = M5P_I2C_PORT,
        .sda_io_num = M5P_GPIO_I2C_SDA,
        .scl_io_num = M5P_GPIO_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t pm1_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = M5P_ADDR_PM1,
        .scl_speed_hz    = 100000,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2c_master_bus_add_device(s_bus, &pm1_cfg, &s_pm1));

    i2c_device_config_t ioe_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = M5P_ADDR_IOE1,
        .scl_speed_hz    = 100000,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2c_master_bus_add_device(s_bus, &ioe_cfg, &s_ioe1));

    i2c_device_config_t tch_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = M5P_ADDR_TOUCH,
        .scl_speed_hz    = 400000,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2c_master_bus_add_device(s_bus, &tch_cfg, &s_touch));

    i2c_device_config_t rtc_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = M5P_ADDR_RTC,
        .scl_speed_hz    = 400000,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(i2c_master_bus_add_device(s_bus, &rtc_cfg, &s_rtc));

    s_inited = true;
    ESP_LOGI(TAG, "Internal I2C1 ready (SDA=%d SCL=%d)", M5P_GPIO_I2C_SDA, M5P_GPIO_I2C_SCL);
    return ESP_OK;
}

esp_err_t m5p_i2c_write_buf(uint8_t addr, const uint8_t *buf, size_t len) {
    if (!s_inited && m5p_i2c_init() != ESP_OK) return ESP_ERR_INVALID_STATE;
    i2c_master_dev_handle_t dev = dev_for_addr(addr);
    if (!dev) return ESP_ERR_NOT_FOUND;

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit(dev, buf, len, 100);
    if (err != ESP_OK) {
        // One retry in case PM1/IOE1 was waking from brief I2C idle
        vTaskDelay(pdMS_TO_TICKS(5));
        err = i2c_master_transmit(dev, buf, len, 100);
    }
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

esp_err_t m5p_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    return m5p_i2c_write_buf(addr, buf, 2);
}

esp_err_t m5p_i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *out, size_t len) {
    if (!s_inited && m5p_i2c_init() != ESP_OK) return ESP_ERR_INVALID_STATE;
    i2c_master_dev_handle_t dev = dev_for_addr(addr);
    if (!dev) return ESP_ERR_NOT_FOUND;

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    esp_err_t err = i2c_master_transmit_receive(dev, &reg, 1, out, len, 100);
    if (err != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(5));
        err = i2c_master_transmit_receive(dev, &reg, 1, out, len, 100);
    }
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

esp_err_t m5p_i2c_bit_on(uint8_t addr, uint8_t reg, uint8_t mask) {
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    uint8_t v = 0;
    esp_err_t err = m5p_i2c_read_reg(addr, reg, &v, 1);
    if (err == ESP_OK) {
        v |= mask;
        err = m5p_i2c_write_reg(addr, reg, v);
    }
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

esp_err_t m5p_i2c_bit_off(uint8_t addr, uint8_t reg, uint8_t mask) {
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    uint8_t v = 0;
    esp_err_t err = m5p_i2c_read_reg(addr, reg, &v, 1);
    if (err == ESP_OK) {
        v &= (uint8_t)~mask;
        err = m5p_i2c_write_reg(addr, reg, v);
    }
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

// ---------- M5IOE1 (0x4F) 14-Pin IO Expander ----------

esp_err_t m5p_ioe_pin_output(uint8_t pin, bool level) {
    if (pin >= 14) return ESP_ERR_INVALID_ARG;
    uint8_t off  = (pin >= 8) ? 1 : 0;
    uint8_t mask = (uint8_t)(1u << (pin & 7));

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    // Push-pull drive (DRV bit = 0)
    m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_DRV_L + off), mask);
    // Set output level first, then direction = OUTPUT (MODE bit = 1)
    if (level) m5p_i2c_bit_on(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_OUT_L + off), mask);
    else       m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_OUT_L + off), mask);
    esp_err_t err = m5p_i2c_bit_on(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_MODE_L + off), mask);
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

esp_err_t m5p_ioe_pin_input(uint8_t pin, bool pull_up) {
    if (pin >= 14) return ESP_ERR_INVALID_ARG;
    uint8_t off  = (pin >= 8) ? 1 : 0;
    uint8_t mask = (uint8_t)(1u << (pin & 7));

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    esp_err_t err = m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_MODE_L + off), mask);
    m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_PD_L + off), mask);
    if (pull_up) m5p_i2c_bit_on(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_PU_L + off), mask);
    else         m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_PU_L + off), mask);
    xSemaphoreGiveRecursive(s_lock);
    return err;
}

esp_err_t m5p_ioe_write(uint8_t pin, bool level) {
    if (pin >= 14) return ESP_ERR_INVALID_ARG;
    uint8_t off  = (pin >= 8) ? 1 : 0;
    uint8_t mask = (uint8_t)(1u << (pin & 7));
    return level
        ? m5p_i2c_bit_on(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_OUT_L + off), mask)
        : m5p_i2c_bit_off(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_OUT_L + off), mask);
}

bool m5p_ioe_read(uint8_t pin, bool *ok) {
    if (ok) *ok = false;
    if (pin >= 14) return false;
    uint8_t off  = (pin >= 8) ? 1 : 0;
    uint8_t mask = (uint8_t)(1u << (pin & 7));
    uint8_t v = 0;
    if (m5p_i2c_read_reg(M5P_ADDR_IOE1, (uint8_t)(IOE_REG_IN_L + off), &v, 1) != ESP_OK) {
        return false;
    }
    if (ok) *ok = true;
    return (v & mask) != 0;
}

esp_err_t m5p_ioe_pwm_init(uint16_t freq_hz) {
    uint8_t buf[3] = {IOE_REG_PWM_FREQ_L, (uint8_t)(freq_hz & 0xFF), (uint8_t)(freq_hz >> 8)};
    return m5p_i2c_write_buf(M5P_ADDR_IOE1, buf, sizeof(buf));
}

esp_err_t m5p_ioe_pwm_set(uint8_t ch, uint8_t pct) {
    if (ch > 1) return ESP_ERR_INVALID_ARG;
    if (pct > 100) pct = 100;
    uint16_t duty = (uint16_t)((4095u * pct) / 100u);
    uint8_t reg_l = (ch == 0) ? IOE_REG_PWM1_L : IOE_REG_PWM2_L;
    uint8_t hi = (uint8_t)(((duty >> 8) & 0x0F) | (pct > 0 ? 0x80 : 0x00));
    uint8_t buf[3] = {reg_l, (uint8_t)(duty & 0xFF), hi};
    return m5p_i2c_write_buf(M5P_ADDR_IOE1, buf, sizeof(buf));
}

// ---------- M5PM1 (0x6E) Power Rail Boot Sequence & Control ----------

esp_err_t m5p_pm1_init(void) {
    if (s_pm1_ready) return ESP_OK;
    esp_err_t err = m5p_i2c_init();
    if (err != ESP_OK) return err;

    // Exact PaperMono power-on sequence verified against M5GFX pmic_ops::papermono_power_on:
    // 1. Disable PM1 I2C auto-sleep & watchdog
    m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_I2C_CFG, 0x00);
    m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_WDT_CNT, 0x00);

    // 2. Enable 5V DCDC, 3.3V LDO, charging, LED_EN default rail (0x17)
    m5p_i2c_bit_on(M5P_ADDR_PM1, PM1_REG_PWR_CFG, 0x17);

    // 3. Keep EPD CS (GPIO 16) HIGH before EPD rail powers up
    gpio_config_t cs_io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_EPD_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs_io);
    gpio_set_level(M5P_GPIO_EPD_CS, 1);

    // 4. Wait for M5IOE1 (0x4F) to finish booting on the 3.3V rail
    uint8_t uid = 0;
    bool ioe_ok = false;
    for (int i = 0; i < 60; i++) {
        if (m5p_i2c_read_reg(M5P_ADDR_IOE1, 0x00, &uid, 1) == ESP_OK) {
            ioe_ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!ioe_ok) {
        ESP_LOGE(TAG, "M5IOE1 (0x4F) did not respond!");
        return ESP_ERR_TIMEOUT;
    }

    // 5. Disable M5IOE1 I2C idle sleep
    m5p_i2c_write_reg(M5P_ADDR_IOE1, IOE_REG_I2C_CFG, 0x00);

    // 6. Power up EPD (P3=pin2) & Touch (P13=pin12), and pulse EPD_RST (P5=pin4) & TOUCH_RST (P6=pin5)
    //    Matches official M5GFX pmic_ops::papermono_power_on (reg 0x04/0x06 bit 0x30 = P13 TOUCH_EN + P14 TF_EN!)
    m5p_ioe_pin_output(M5P_IOE_EPD_EN, true);
    m5p_ioe_pin_output(M5P_IOE_TOUCH_EN, true);
    m5p_ioe_pin_output(M5P_IOE_TF_EN, true);
    m5p_ioe_pin_output(M5P_IOE_EPD_RST, false);
    m5p_ioe_pin_output(M5P_IOE_TOUCH_RST, false);
    vTaskDelay(pdMS_TO_TICKS(15));
    m5p_ioe_write(M5P_IOE_EPD_RST, true);
    m5p_ioe_write(M5P_IOE_TOUCH_RST, true);
    vTaskDelay(pdMS_TO_TICKS(60)); // Allow FT6336G MCU to boot after TOUCH_EN + TOUCH_RST release

    // 7. Configure MicroSD DET (P1=pin0 input pull-up)
    m5p_ioe_pin_input(M5P_IOE_TF_DET, true);

    // 8. Configure frontlight PWM0 on M5PM1 GPIO3 @ 5 kHz (push-pull + special func 11)
    m5p_i2c_bit_off(M5P_ADDR_PM1, PM1_REG_GPIO_DRV, (1u << 3));
    m5p_i2c_bit_on(M5P_ADDR_PM1, PM1_REG_GPIO_FUNC0, 0xC0);
    uint8_t fbuf[3] = {PM1_REG_PWM_FREQ_L, (uint8_t)(5000 & 0xFF), (uint8_t)(5000 >> 8)};
    m5p_i2c_write_buf(M5P_ADDR_PM1, fbuf, sizeof(fbuf));

    // 9. Configure RGB LED pins on M5IOE1 (Green=P8/PWM2, Blue=P9/PWM1 @ 5 kHz)
    m5p_ioe_pin_output(M5P_IOE_RGB_GREEN, false);
    m5p_ioe_pin_output(M5P_IOE_RGB_BLUE, false);
    m5p_ioe_pwm_init(5000);

    s_pm1_ready = true;
    ESP_LOGI(TAG, "M5PM1 (0x6E) + M5IOE1 (0x4F, UID=0x%02X) initialized!", uid);
    return ESP_OK;
}

esp_err_t m5p_pm1_set_frontlight(uint8_t pct) {
    if (!s_pm1_ready) m5p_pm1_init();
    if (pct > 100) pct = 100;
    if (pct == 0) {
        return m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_PWM0_HC, 0x00);
    }
    // Perceptually smooth quadratic brightness curve (matches Light_M5PaperMono)
    uint32_t b255 = ((uint32_t)pct * 255u) / 100u;
    if (b255 < 12) b255 = 12; // ensure visible dim glow at low percentages
    uint32_t br = b255 * b255;
    uint8_t buf[3] = {
        PM1_REG_PWM0_L,
        (uint8_t)((br >> 4) & 0xFF),
        (uint8_t)(((br >> 12) & 0x0F) | 0x10), // EN=1
    };
    return m5p_i2c_write_buf(M5P_ADDR_PM1, buf, sizeof(buf));
}

esp_err_t m5p_pm1_set_red_led(bool on) {
    if (!s_pm1_ready) return ESP_ERR_INVALID_STATE;
    return on
        ? m5p_i2c_bit_on(M5P_ADDR_PM1, PM1_REG_PWR_CFG, (1u << 4))
        : m5p_i2c_bit_off(M5P_ADDR_PM1, PM1_REG_PWR_CFG, (1u << 4));
}

int m5p_pm1_read_vbat_mv(void) {
    if (!s_pm1_ready) return -1;
    uint8_t b[2] = {0};
    if (m5p_i2c_read_reg(M5P_ADDR_PM1, PM1_REG_VBAT_L, b, 2) != ESP_OK) return -1;
    return (int)b[0] | ((int)b[1] << 8);
}

int m5p_pm1_read_vin_mv(void) {
    if (!s_pm1_ready) return -1;
    uint8_t b[2] = {0};
    if (m5p_i2c_read_reg(M5P_ADDR_PM1, PM1_REG_VIN_L, b, 2) != ESP_OK) return -1;
    return (int)b[0] | ((int)b[1] << 8);
}

void m5p_pm1_shutdown(void) {
    if (!s_pm1_ready) m5p_pm1_init();
    vTaskDelay(pdMS_TO_TICKS(120));
    m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_SYS_CMD, 0xA1); // KEY=0xA, CMD=01 (shutdown)
    vTaskDelay(pdMS_TO_TICKS(500));
}

void m5p_pm1_reboot(void) {
    if (!s_pm1_ready) m5p_pm1_init();
    vTaskDelay(pdMS_TO_TICKS(120));
    m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_SYS_CMD, 0xA2); // KEY=0xA, CMD=10 (reboot)
    vTaskDelay(pdMS_TO_TICKS(500));
}

void m5p_pm1_download_mode(void) {
    if (!s_pm1_ready) m5p_pm1_init();
    vTaskDelay(pdMS_TO_TICKS(120));
    m5p_i2c_write_reg(M5P_ADDR_PM1, PM1_REG_SYS_CMD, 0xA3); // KEY=0xA, CMD=11 (download)
    vTaskDelay(pdMS_TO_TICKS(500));
}
