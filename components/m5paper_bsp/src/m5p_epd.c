// M5Stack PaperMono-Lite SSD1677 480x800 E-Ink Driver (SPI2 @ 20 MHz, Built-in OTP Waveforms)
// - Native 480x800 portrait default + runtime 800x480 landscape rotation!
// - Fast partial refresh (~300ms, zero black flash) via built-in OTP 0xFF differential waveform
// - Automatic periodic clean full refresh (OTP Mode 1) to eliminate ghosting (default every 10 partials)
// - Puts SSD1677 into Deep Sleep Mode 1 (0x10 0x01) immediately after every refresh for ultra-low power!

#include "byok_bsp.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "m5p_epd";

#define EPD_NATIVE_W     800
#define EPD_NATIVE_H     480
#define EPD_NATIVE_ROW   (EPD_NATIVE_W / 8)        // 100 bytes per native gate row
#define EPD_FRAME_BYTES  (EPD_NATIVE_ROW * EPD_NATIVE_H) // 48,000 bytes
#define EPD_SPI_HZ       (20 * 1000 * 1000)
#define EPD_SPI_CHUNK    4092

// SSD1677 commands (verified against official M5PaperMono-OTP-Demo & M5GFX Panel_SSD1677)
#define CMD_DEEP_SLEEP         0x10
#define CMD_DATA_ENTRY_MODE    0x11
#define CMD_SOFT_RESET         0x12
#define CMD_MASTER_ACTIVATION  0x20
#define CMD_UPDATE_CTRL1       0x21
#define CMD_UPDATE_CTRL2       0x22
#define CMD_WRITE_RAM_1        0x24
#define CMD_WRITE_RAM_2        0x26
#define CMD_RAM_X_RANGE        0x44
#define CMD_RAM_Y_RANGE        0x45
#define CMD_RAM_X_COUNTER      0x4E
#define CMD_RAM_Y_COUNTER      0x4F

// Logical framebuffer (480x800 or 800x480 row-major, 1=black ink, 0=white paper)
static uint8_t *s_fb          = NULL;
// Native controller framebuffer (800x480 packed along X, 1=white, 0=black per SSD1677 RAM)
static uint8_t *s_epd_frame   = NULL;
// Last transmitted native frame (used to skip no-op flushes!)
static uint8_t *s_sent_frame  = NULL;
// DMA-capable internal staging buffer for SPI2 bursts
static uint8_t *s_dma_buf     = NULL;

static spi_device_handle_t s_spi = NULL;
static SemaphoreHandle_t   s_lock = NULL;

static bool    s_inited         = false;
static bool    s_baseline_ready = false;
static bool    s_landscape      = false; // false = 480x800 Portrait (default), true = 800x480 Landscape
static bool    s_dark_mode      = false; // E-Ink looks crispest in Light paper mode by default
static uint8_t s_contrast       = BYOK_LCD_DEFAULT_CONTRAST;
static uint8_t s_bias_idx       = 0;     // 0=Auto(10), 1=Fast(16), 2=Clean(5), 3=Full(1)
static int     s_partial_cnt    = 0;

int m5p_lcd_width(void)  { return s_landscape ? 800 : 480; }
int m5p_lcd_height(void) { return s_landscape ? 480 : 800; }
int m5p_lcd_stride(void) { return m5p_lcd_width() / 8; }
bool m5p_lcd_is_landscape(void) { return s_landscape; }

void m5p_lcd_set_landscape(bool landscape) {
    if (s_landscape != landscape) {
        s_landscape = landscape;
        if (s_fb) memset(s_fb, 0x00, EPD_FRAME_BYTES);
    }
}

uint8_t *byok_lcd_framebuffer(void) {
    return s_fb;
}

void byok_lcd_clear(bool white) {
    if (s_fb) memset(s_fb, white ? 0x00 : 0xFF, EPD_FRAME_BYTES);
}

void byok_lcd_set_contrast(uint8_t val) {
    if (val < 0x10) val = 0x10;
    if (val > 0xF8) val = 0xF8;
    s_contrast = val;
}
uint8_t byok_lcd_get_contrast(void) { return s_contrast; }

void byok_lcd_set_bias(uint8_t bias_idx) {
    if (bias_idx > 3) bias_idx = 0;
    s_bias_idx = bias_idx;
}
uint8_t byok_lcd_get_bias(void) { return s_bias_idx; }

const char *byok_lcd_bias_str(uint8_t bias_idx) {
    static const char *names[4] = {"Auto10", "Fast16", "Clean5", "Full"};
    return (bias_idx <= 3) ? names[bias_idx] : "Auto10";
}

void byok_lcd_set_dark_mode(bool dark) {
    if (s_dark_mode != dark) {
        s_dark_mode = dark;
        s_baseline_ready = false; // Force crisp full-refresh polarity flip
    }
}
bool byok_lcd_get_dark_mode(void) { return s_dark_mode; }

// ---------- Low-Level SPI2 Transport ----------

static bool epd_wait_ready(uint32_t timeout_ms) {
    vTaskDelay(pdMS_TO_TICKS(2));
    int64_t t0 = esp_timer_get_time() / 1000LL;
    while (gpio_get_level(M5P_GPIO_EPD_BUSY)) {
        if ((esp_timer_get_time() / 1000LL) - t0 >= (int64_t)timeout_ms) {
            ESP_LOGE(TAG, "SSD1677 BUSY timeout (%lu ms)", (unsigned long)timeout_ms);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return true;
}

static void epd_hw_reset(void) {
    m5p_ioe_pin_output(M5P_IOE_EPD_EN, true);
    m5p_ioe_pin_output(M5P_IOE_EPD_RST, false);
    vTaskDelay(pdMS_TO_TICKS(10));
    m5p_ioe_write(M5P_IOE_EPD_RST, true);
    vTaskDelay(pdMS_TO_TICKS(10));
}

static void epd_spi_begin(void) {
    spi_device_acquire_bus(s_spi, portMAX_DELAY);
    gpio_set_level(M5P_GPIO_EPD_CS, 0);
}

static void epd_spi_end(void) {
    gpio_set_level(M5P_GPIO_EPD_CS, 1);
    spi_device_release_bus(s_spi);
}

static void epd_tx(const uint8_t *data, size_t len, bool is_data, bool invert) {
    if (!s_spi || len == 0) return;
    gpio_set_level(M5P_GPIO_EPD_DC, is_data ? 1 : 0);

    while (len > 0) {
        size_t chunk = (len > EPD_SPI_CHUNK) ? EPD_SPI_CHUNK : len;
        spi_transaction_t tr;
        memset(&tr, 0, sizeof(tr));
        tr.length = chunk * 8;

        if (!invert && chunk <= 4) {
            tr.flags = SPI_TRANS_USE_TXDATA;
            memcpy(tr.tx_data, data, chunk);
        } else {
            if (invert) {
                for (size_t i = 0; i < chunk; i++) s_dma_buf[i] = (uint8_t)~data[i];
            } else {
                memcpy(s_dma_buf, data, chunk);
            }
            tr.tx_buffer = s_dma_buf;
        }
        spi_device_polling_transmit(s_spi, &tr);
        data += chunk;
        len  -= chunk;
    }
}

static inline void epd_cmd(uint8_t cmd) {
    epd_tx(&cmd, 1, false, false);
}

static inline void epd_data(const uint8_t *buf, size_t len, bool invert) {
    epd_tx(buf, len, true, invert);
}

static void epd_reg1(uint8_t cmd, uint8_t v0) {
    epd_cmd(cmd);
    epd_data(&v0, 1, false);
}

static void epd_regn(uint8_t cmd, const uint8_t *vals, size_t n) {
    epd_cmd(cmd);
    epd_data(vals, n, false);
}

static void epd_u16(uint16_t v) {
    uint8_t b[2] = {(uint8_t)(v & 0xFF), (uint8_t)(v >> 8)};
    epd_data(b, 2, false);
}

static void epd_set_full_window(void) {
    // 0x03: X increment, Y increment (matches official M5PaperMono-OTP-Demo)
    epd_reg1(CMD_DATA_ENTRY_MODE, 0x03);
    epd_cmd(CMD_RAM_X_RANGE);
    epd_u16(0);
    epd_u16(EPD_NATIVE_W - 1);
    epd_cmd(CMD_RAM_Y_RANGE);
    epd_u16(0);
    epd_u16(EPD_NATIVE_H - 1);
    epd_cmd(CMD_RAM_X_COUNTER);
    epd_u16(0);
    epd_cmd(CMD_RAM_Y_COUNTER);
    epd_u16(0);
}

static bool epd_init_mono_regs(void) {
    if (!epd_wait_ready(5000)) return false;
    epd_spi_begin();
    epd_cmd(CMD_SOFT_RESET);
    epd_spi_end();
    vTaskDelay(pdMS_TO_TICKS(10));
    if (!epd_wait_ready(5000)) return false;

    static const uint8_t BOOSTER[5]  = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
    static const uint8_t GATE_CFG[3] = {0xDF, 0x01, 0x02}; // 480 gates, SM=1, TB=0

    epd_spi_begin();
    epd_reg1(0x18, 0x80); // Internal temp sensor
    epd_regn(0x0C, BOOSTER, sizeof(BOOSTER));
    epd_regn(0x01, GATE_CFG, sizeof(GATE_CFG));
    epd_reg1(0x3C, 0x01); // Border waveform
    epd_reg1(CMD_UPDATE_CTRL1, 0x00);
    epd_set_full_window();
    epd_spi_end();
    return true;
}

static void epd_deep_sleep_locked(void) {
    epd_spi_begin();
    epd_reg1(CMD_DEEP_SLEEP, 0x01); // Deep Sleep Mode 1: retains internal RAM for partial update!
    epd_spi_end();
    vTaskDelay(pdMS_TO_TICKS(5));
}

// Convert logical s_fb (1=ink, 0=paper) -> SSD1677 native s_epd_frame (800x480, 1=white, 0=black).
// Verified against M5GFX Panel_SSD1677 (rotation_offset=3, Y reversed in Panel_SSD1677):
//   In OTP-Demo coordinates (entry mode 0x03, Y non-reversed):
//   Portrait (ux in 0..479, uy in 0..799) -> rx = uy (0..799), ry = ux (0..479).
//   Landscape (ux in 0..799, uy in 0..479) -> rx = ux (0..799), ry = 479 - uy (0..479).
static void pack_logical_to_native(void) {
    const uint8_t white_byte = s_dark_mode ? 0x00 : 0xFF;
    if (!s_landscape) {
        // Portrait 480x800 -> Native 800x480: fast 8x8 tile transpose (~0.8 ms on 240MHz ESP32-S3!)
        // For each portrait column ux (0..479) -> native row ry = ux (0..479)
        // For each portrait row    uy (0..799) -> native col rx = uy (0..799)
        const int src_stride = 60; // 480 / 8
        for (int tx = 0; tx < 60; tx++) {       // 60 horizontal byte columns (ux = tx*8 .. tx*8+7)
            int ry_base = tx * 8;
            for (int ty = 0; ty < 100; ty++) {  // 100 vertical 8-row groups (uy = ty*8 .. ty*8+7)
                const uint8_t *sp = s_fb + (ty * 8) * src_stride + tx;
                uint8_t s0 = sp[0 * src_stride];
                uint8_t s1 = sp[1 * src_stride];
                uint8_t s2 = sp[2 * src_stride];
                uint8_t s3 = sp[3 * src_stride];
                uint8_t s4 = sp[4 * src_stride];
                uint8_t s5 = sp[5 * src_stride];
                uint8_t s6 = sp[6 * src_stride];
                uint8_t s7 = sp[7 * src_stride];

                if ((s0 | s1 | s2 | s3 | s4 | s5 | s6 | s7) == 0) {
                    // Fast skip for pure background 8x8 tiles (vast majority of e-book/UI pages!)
                    for (int k = 0; k < 8; k++) {
                        s_epd_frame[(ry_base + k) * EPD_NATIVE_ROW + ty] = white_byte;
                    }
                    continue;
                }

                for (int bit = 0; bit < 8; bit++) {
                    uint8_t m = (uint8_t)(0x80u >> bit);
                    uint8_t out = 0;
                    if (s0 & m) out |= 0x80;
                    if (s1 & m) out |= 0x40;
                    if (s2 & m) out |= 0x20;
                    if (s3 & m) out |= 0x10;
                    if (s4 & m) out |= 0x08;
                    if (s5 & m) out |= 0x04;
                    if (s6 & m) out |= 0x02;
                    if (s7 & m) out |= 0x01;
                    // SSD1677 RAM: 1 = white, 0 = black; s_fb: 1 = ink, 0 = paper
                    s_epd_frame[(ry_base + bit) * EPD_NATIVE_ROW + ty] = s_dark_mode ? out : (uint8_t)~out;
                }
            }
        }
    } else {
        // Landscape 800x480 -> Native 800x480: row-flip Y (ry = 479 - uy)
        for (int uy = 0; uy < 480; uy++) {
            const uint8_t *src = s_fb + uy * EPD_NATIVE_ROW;
            uint8_t *dst = s_epd_frame + (479 - uy) * EPD_NATIVE_ROW;
            if (s_dark_mode) {
                memcpy(dst, src, EPD_NATIVE_ROW);
            } else {
                for (int i = 0; i < EPD_NATIVE_ROW; i++) dst[i] = (uint8_t)~src[i];
            }
        }
    }
}

static bool epd_refresh_full_locked(void) {
    int64_t t0 = esp_timer_get_time();
    epd_hw_reset();
    if (!epd_init_mono_regs()) return false;

    // Step 1: Synchronize controller drive state with inverted frame (official OTP Mode 1 sequence)
    epd_spi_begin();
    epd_reg1(CMD_UPDATE_CTRL2, 0xF8);
    epd_set_full_window();
    epd_cmd(CMD_WRITE_RAM_1);
    epd_data(s_epd_frame, EPD_FRAME_BYTES, true);
    epd_cmd(CMD_MASTER_ACTIVATION);
    epd_spi_end();
    if (!epd_wait_ready(15000)) return false;

    // Step 2: Run built-in OTP Mode 1 (0x14) and load BOTH RAM planes for clean partial baseline
    epd_spi_begin();
    epd_reg1(CMD_UPDATE_CTRL2, 0x14);
    epd_set_full_window();
    epd_cmd(CMD_WRITE_RAM_2);
    epd_data(s_epd_frame, EPD_FRAME_BYTES, false);
    epd_set_full_window();
    epd_cmd(CMD_WRITE_RAM_1);
    epd_data(s_epd_frame, EPD_FRAME_BYTES, false);
    epd_cmd(CMD_MASTER_ACTIVATION);
    epd_spi_end();
    if (!epd_wait_ready(15000)) return false;

    memcpy(s_sent_frame, s_epd_frame, EPD_FRAME_BYTES);
    s_baseline_ready = true;
    s_partial_cnt = 0;
    epd_deep_sleep_locked();
    ESP_LOGD(TAG, "Full OTP refresh in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
    return true;
}

static bool epd_refresh_partial_locked(void) {
    if (!s_baseline_ready) {
        return epd_refresh_full_locked();
    }
    int64_t t0 = esp_timer_get_time();
    // Wake from Deep Sleep Mode 1 via HW reset (NO software reset so RAM2 baseline stays intact!)
    epd_hw_reset();
    if (!epd_wait_ready(5000)) return false;

    epd_spi_begin();
    epd_reg1(0x3C, 0x80); // Float border during partial update so edges don't flash!
    epd_set_full_window();
    epd_cmd(CMD_WRITE_RAM_1);
    epd_data(s_epd_frame, EPD_FRAME_BYTES, false);
    epd_reg1(CMD_UPDATE_CTRL1, 0x00);
    epd_reg1(CMD_UPDATE_CTRL2, 0xFF); // Built-in OTP fast partial differential waveform
    epd_cmd(CMD_MASTER_ACTIVATION);
    epd_spi_end();
    if (!epd_wait_ready(10000)) return false;

    memcpy(s_sent_frame, s_epd_frame, EPD_FRAME_BYTES);
    s_partial_cnt++;
    epd_deep_sleep_locked();
    ESP_LOGD(TAG, "Partial OTP refresh #%d in %lld ms", s_partial_cnt,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return true;
}

static int partial_limit_for_bias(void) {
    switch (s_bias_idx) {
        case 1:  return 16; // Fast16
        case 2:  return 5;  // Clean5
        case 3:  return 0;  // Always full
        default: return 10; // Auto10 (M5Stack recommended default)
    }
}

void byok_lcd_flush(void) {
    if (!s_inited || !s_fb) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    pack_logical_to_native();
    if (s_baseline_ready && memcmp(s_epd_frame, s_sent_frame, EPD_FRAME_BYTES) == 0) {
        // Nothing changed on glass — skip refresh completely!
        if (s_lock) xSemaphoreGive(s_lock);
        return;
    }

    int limit = partial_limit_for_bias();
    if (!s_baseline_ready || limit == 0 || s_partial_cnt >= limit) {
        epd_refresh_full_locked();
    } else {
        epd_refresh_partial_locked();
    }

    if (s_lock) xSemaphoreGive(s_lock);
}

void m5p_lcd_flush_full(void) {
    if (!s_inited || !s_fb) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    pack_logical_to_native();
    epd_refresh_full_locked();
    if (s_lock) xSemaphoreGive(s_lock);
}

void m5p_lcd_sleep(void) {
    if (!s_inited) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    epd_deep_sleep_locked();
    if (s_lock) xSemaphoreGive(s_lock);
}

int byok_lcd_init(void) {
    if (s_inited) return 0;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();

    // Ensure M5PM1 + M5IOE1 rails are powered first
    if (m5p_pm1_init() != ESP_OK) {
        ESP_LOGE(TAG, "PM1/IOE1 init failed before EPD init");
        return -1;
    }

    // Allocate framebuffers in 8 MB OPI PSRAM + DMA staging buffer in internal DRAM
    s_fb         = heap_caps_calloc(1, EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_epd_frame  = heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_sent_frame = heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_dma_buf    = heap_caps_malloc(EPD_SPI_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_fb || !s_epd_frame || !s_sent_frame || !s_dma_buf) {
        ESP_LOGE(TAG, "Failed to allocate EPD framebuffers");
        return -1;
    }

    gpio_config_t out_io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_EPD_CS) | (1ULL << M5P_GPIO_EPD_DC),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_io);
    gpio_set_level(M5P_GPIO_EPD_CS, 1);
    gpio_set_level(M5P_GPIO_EPD_DC, 0);

    gpio_config_t busy_io = {
        .pin_bit_mask = (1ULL << M5P_GPIO_EPD_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&busy_io);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = M5P_GPIO_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = M5P_GPIO_EPD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_SPI_CHUNK,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return -1;
    }

    spi_device_interface_config_t dev_cfg = {
        .mode = 0,
        .clock_speed_hz = EPD_SPI_HZ,
        .spics_io_num = -1, // Software CS for multi-chunk RAM streams
        .flags = SPI_DEVICE_HALFDUPLEX,
        .queue_size = 1,
    };
    err = spi_bus_add_device(SPI2_HOST, &dev_cfg, &s_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(err));
        return -1;
    }

    s_inited = true;
    s_baseline_ready = false;
    s_partial_cnt = 0;

    ESP_LOGI(TAG, "SSD1677 480x800 E-Ink initialized (SPI2 @ 20MHz, OTP partial+full)");
    return 0;
}
