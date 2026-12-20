// UC1611s 240x80 monochrome LCD driver over ESP32-S3 Hardware I2C @ 1 MHz (Fast-Mode Plus).
// Uses exact factory BYOK 1/80 MUX duty cycle (0xF1 0x4F, partial 0..79, N-line inv 0xC8 0x39)
// with dirty bounding-box burst transfers for smooth 40-80+ FPS UI animations.

#include "byok_bsp.h"
#include <string.h>
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "byok_lcd";

#define LCD_ADDR_CMD    0x38
#define LCD_ADDR_DATA   0x39
#define LCD_I2C_HZ      1000000 // Exact stock BYOK gclcd1611 bus speed (1 MHz)
#define LCD_PAGES       (BYOK_LCD_H / 8)
#define LCD_PAGESZ      (LCD_PAGES * BYOK_LCD_W)
#define LCD_PAGE_OFFSET 0

static uint8_t s_fb[BYOK_LCD_FBSIZE];
static uint8_t s_pages[LCD_PAGESZ];
static uint8_t s_sent[LCD_PAGESZ];
static uint8_t s_txbuf[LCD_PAGESZ];
static bool    s_sent_valid = false;
static uint8_t s_contrast   = BYOK_LCD_DEFAULT_CONTRAST;
static uint8_t s_bias_idx   = 1; // 0xE9 = 1/10 default
static bool    s_dark_mode  = false;
static int     s_err        = 0;
static SemaphoreHandle_t s_lock = NULL;

static i2c_master_bus_handle_t s_bus     = NULL;
static i2c_master_dev_handle_t s_dev_cmd = NULL;
static i2c_master_dev_handle_t s_dev_dat = NULL;

static esp_err_t i2c_hw_init(void) {
    if (s_bus) return ESP_OK;

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BYOK_GPIO_LCD_SDA,
        .scl_io_num = BYOK_GPIO_LCD_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t cfg_cmd = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = LCD_ADDR_CMD,
        .scl_speed_hz    = LCD_I2C_HZ,
        .flags.disable_ack_check = true,
    };
    err = i2c_master_bus_add_device(s_bus, &cfg_cmd, &s_dev_cmd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add cmd dev failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t cfg_dat = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = LCD_ADDR_DATA,
        .scl_speed_hz    = LCD_I2C_HZ,
        .flags.disable_ack_check = true,
    };
    err = i2c_master_bus_add_device(s_bus, &cfg_dat, &s_dev_dat);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add dat dev failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static inline void lcd_cmd(uint8_t b) {
    if (!s_dev_cmd) return;
    if (i2c_master_transmit(s_dev_cmd, &b, 1, 100) != ESP_OK && s_err++ < 8) {
        ESP_LOGE(TAG, "cmd 0x%02x tx err", b);
    }
}

static inline void lcd_dat(uint8_t b) {
    if (!s_dev_dat) return;
    if (i2c_master_transmit(s_dev_dat, &b, 1, 100) != ESP_OK && s_err++ < 8) {
        ESP_LOGE(TAG, "data 0x%02x tx err", b);
    }
}

static inline void lcd_dat_burst(const uint8_t *buf, size_t len) {
    if (!s_dev_dat || len == 0) return;
    if (i2c_master_transmit(s_dev_dat, buf, len, 200) != ESP_OK && s_err++ < 8) {
        ESP_LOGE(TAG, "burst %u bytes tx err", (unsigned)len);
    }
}

static void set_window(int col0, int col1, int page0, int page1) {
    // Batch consecutive commands where possible; UC1611s accepts multi-byte cmd streams on 0x38
    static const uint8_t c_hdr[3] = {0x89, 0xF8, 0xF5};
    i2c_master_transmit(s_dev_cmd, c_hdr, sizeof(c_hdr), 100);
    lcd_dat((uint8_t)(page0 + LCD_PAGE_OFFSET));
    lcd_cmd(0xF7); lcd_dat((uint8_t)(page1 + LCD_PAGE_OFFSET));
    lcd_cmd(0xF4); lcd_dat((uint8_t)col0);
    lcd_cmd(0xF6); lcd_dat((uint8_t)col1);
    static const uint8_t c_end[2] = {0xF9, 0x01};
    i2c_master_transmit(s_dev_cmd, c_end, sizeof(c_end), 100);
}

static void pack_pages(const uint8_t *src, uint8_t *dst) {
    for (int page = 0; page < LCD_PAGES; page++) {
        const uint8_t *r0 = src + (page * 8 + 0) * BYOK_LCD_STRIDE;
        const uint8_t *r1 = r0 + BYOK_LCD_STRIDE;
        const uint8_t *r2 = r1 + BYOK_LCD_STRIDE;
        const uint8_t *r3 = r2 + BYOK_LCD_STRIDE;
        const uint8_t *r4 = r3 + BYOK_LCD_STRIDE;
        const uint8_t *r5 = r4 + BYOK_LCD_STRIDE;
        const uint8_t *r6 = r5 + BYOK_LCD_STRIDE;
        const uint8_t *r7 = r6 + BYOK_LCD_STRIDE;
        uint8_t *out = dst + page * BYOK_LCD_W;
        for (int bc = 0; bc < BYOK_LCD_STRIDE; bc++) {
            uint8_t v0 = r0[bc], v1 = r1[bc], v2 = r2[bc], v3 = r3[bc];
            uint8_t v4 = r4[bc], v5 = r5[bc], v6 = r6[bc], v7 = r7[bc];
            for (int x = 0; x < 8; x++) {
                uint8_t m = (uint8_t)(0x80u >> x);
                uint8_t b = 0;
                if (v0 & m) b |= 0x01;
                if (v1 & m) b |= 0x02;
                if (v2 & m) b |= 0x04;
                if (v3 & m) b |= 0x08;
                if (v4 & m) b |= 0x10;
                if (v5 & m) b |= 0x20;
                if (v6 & m) b |= 0x40;
                if (v7 & m) b |= 0x80;
                *out++ = s_dark_mode ? b : (uint8_t)~b; // panel runs inverted (0xA7)
            }
        }
    }
}

uint8_t *byok_lcd_framebuffer(void) {
    return s_fb;
}

void byok_lcd_clear(bool white) {
    memset(s_fb, white ? 0x00 : 0xFF, sizeof(s_fb));
}

void byok_lcd_set_contrast(uint8_t val) {
    if (val < 0x10) val = 0x10;
    if (val > 0xF8) val = 0xF8;
    s_contrast = val;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    lcd_cmd(0x81);
    lcd_dat(val);
    if (s_lock) xSemaphoreGive(s_lock);
}

uint8_t byok_lcd_get_contrast(void) {
    return s_contrast;
}

void byok_lcd_set_bias(uint8_t bias_idx) {
    if (bias_idx > 3) bias_idx = 1;
    s_bias_idx = bias_idx;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    lcd_cmd((uint8_t)(0xE8 + bias_idx));
    if (s_lock) xSemaphoreGive(s_lock);
}

uint8_t byok_lcd_get_bias(void) {
    return s_bias_idx;
}

const char *byok_lcd_bias_str(uint8_t bias_idx) {
    static const char *names[4] = {"1/5", "1/10", "1/11", "1/12"};
    return (bias_idx <= 3) ? names[bias_idx] : "1/10";
}

void byok_lcd_set_dark_mode(bool dark) {
    if (s_dark_mode != dark) {
        s_dark_mode = dark;
        s_sent_valid = false; // force full-frame refresh with new polarity
    }
}

bool byok_lcd_get_dark_mode(void) {
    return s_dark_mode;
}

void byok_lcd_flush(void) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    pack_pages(s_fb, s_pages);

    if (!s_sent_valid) {
        set_window(0, BYOK_LCD_W - 1, 0, LCD_PAGES - 1);
        lcd_dat_burst(s_pages, LCD_PAGESZ);
        memcpy(s_sent, s_pages, LCD_PAGESZ);
        s_sent_valid = true;
        if (s_lock) xSemaphoreGive(s_lock);
        return;
    }

    // Tight dirty bounding box (page0..page1, col0..col1) for 60-100+ FPS partial animation updates
    int pg0 = LCD_PAGES, pg1 = -1;
    int col0 = BYOK_LCD_W, col1 = -1;
    for (int pg = 0; pg < LCD_PAGES; pg++) {
        const uint8_t *cur = &s_pages[pg * BYOK_LCD_W];
        const uint8_t *old = &s_sent[pg * BYOK_LCD_W];
        if (memcmp(cur, old, BYOK_LCD_W) == 0) continue;
        if (pg < pg0) pg0 = pg;
        if (pg > pg1) pg1 = pg;
        int c0 = 0;
        while (c0 < BYOK_LCD_W && cur[c0] == old[c0]) c0++;
        int c1 = BYOK_LCD_W - 1;
        while (c1 > c0 && cur[c1] == old[c1]) c1--;
        if (c0 < col0) col0 = c0;
        if (c1 > col1) col1 = c1;
    }

    if (pg1 >= pg0 && col1 >= col0) {
        int w = col1 - col0 + 1;
        set_window(col0, col1, pg0, pg1);
        size_t n = 0;
        for (int pg = pg0; pg <= pg1; pg++) {
            memcpy(&s_txbuf[n], &s_pages[pg * BYOK_LCD_W + col0], (size_t)w);
            n += (size_t)w;
        }
        lcd_dat_burst(s_txbuf, n);
        for (int pg = pg0; pg <= pg1; pg++) {
            memcpy(&s_sent[pg * BYOK_LCD_W + col0], &s_pages[pg * BYOK_LCD_W + col0], (size_t)w);
        }
    }

    if (s_lock) xSemaphoreGive(s_lock);
}

static const uint8_t s_init_tbl[] = {
    0x00, 0xC9, 0x01, 0xAC,   // Display OFF (1-bit B&W)
    0x00, 0x2D,               // Panel loading / internal charge pump
    0x00, 0x24,               // Temp compensation
    0x00, 0xE9,               // Bias ratio 1/10
    0x00, 0xA3,               // Line rate
    0x00, 0xC4,               // LCD mapping (MX=1, MY=0)
    0x00, 0x88,               // RAM address control
    0x00, 0x81, 0x01, 0x50,   // Initial VBIAS (overridden below by s_contrast)
    0x00, 0xC8, 0x01, 0x39,   // N-Line Inversion = 0x39 (eliminates crosstalk)
    0x00, 0xF1, 0x01, 0x4F,   // COM End = 79 -> 1/80 MUX duty cycle (2x contrast margin)
    0x00, 0xF2, 0x01, 0x00,   // Partial Display Start = 0
    0x00, 0xF3, 0x01, 0x4F,   // Partial Display End = 79
    0x00, 0x85,               // Partial Display Enable ON
    0x00, 0x95,               // 1-bit B&W pattern config (no grayscale 0xD2/0xD5)
    0x00, 0xA7,               // Inverse display ON
};

int byok_lcd_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    s_err = 0;
    s_sent_valid = false;
    if (i2c_hw_init() != ESP_OK) return -1;

    vTaskDelay(pdMS_TO_TICKS(150));
    lcd_cmd(0xE1);
    lcd_dat(0xE2);
    vTaskDelay(pdMS_TO_TICKS(150));

    for (unsigned i = 0; i + 1 < sizeof(s_init_tbl); i += 2) {
        if (s_init_tbl[i]) lcd_dat(s_init_tbl[i + 1]);
        else lcd_cmd(s_init_tbl[i + 1]);
    }
    lcd_cmd(0x81);
    lcd_dat(s_contrast);

    // Clear entire 20-page UC1611s RAM in fast bursts so outer margins remain light
    set_window(0, 239, 0, 19);
    memset(s_txbuf, 0xFF, BYOK_LCD_W * 10);
    lcd_dat_burst(s_txbuf, BYOK_LCD_W * 10);
    lcd_dat_burst(s_txbuf, BYOK_LCD_W * 10);

    byok_lcd_clear(true);
    lcd_cmd(0xC9);
    lcd_dat(0xAD);
    int64_t t0 = esp_timer_get_time();
    byok_lcd_flush();
    int64_t dt_us = esp_timer_get_time() - t0;
    ESP_LOGI(TAG, "UC1611s 240x80 LCD initialized (1MHz HW I2C, full flush=%lld.%lldms, VBIAS=0x%02X, err=%d)",
             (long long)(dt_us / 1000), (long long)((dt_us % 1000) / 100), s_contrast, s_err);
    return s_err ? -1 : 0;
}
