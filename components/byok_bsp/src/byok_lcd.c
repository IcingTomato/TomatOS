// UC1611s 240x80 monochrome LCD driver over bit-banged I2C for BYOK B01.
// Uses exact factory BYOK 1/80 MUX duty cycle (0xF1 0x4F, partial 0..79, N-line inv 0xC8 0x39).

#include "byok_bsp.h"
#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "byok_lcd";

#define LCD_ADDR_CMD    0x38
#define LCD_ADDR_DATA   0x39
#define LCD_PAGES       (BYOK_LCD_H / 8)
#define LCD_PAGESZ      (LCD_PAGES * BYOK_LCD_W)
#define LCD_PAGE_OFFSET 0

static uint8_t s_fb[BYOK_LCD_FBSIZE];
static uint8_t s_pages[LCD_PAGESZ];
static uint8_t s_sent[LCD_PAGESZ];
static bool    s_sent_valid = false;
static uint8_t s_contrast   = BYOK_LCD_DEFAULT_CONTRAST;
static uint8_t s_bias_idx   = 1; // 0xE9 = 1/10 default
static int     s_err        = 0;
static SemaphoreHandle_t s_lock = NULL;

#define BB_DLY() esp_rom_delay_us(2)

static inline void bb_sda(int v) { gpio_set_level(BYOK_GPIO_LCD_SDA, v); }
static inline void bb_scl(int v) { gpio_set_level(BYOK_GPIO_LCD_SCL, v); }

static void bb_bus_init(void) {
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BYOK_GPIO_LCD_SDA) | (1ULL << BYOK_GPIO_LCD_SCL),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    bb_sda(1);
    bb_scl(1);
    BB_DLY();
}

static void bb_start(void) {
    bb_sda(1); BB_DLY();
    bb_scl(1); BB_DLY();
    bb_sda(0); BB_DLY();
    bb_scl(0); BB_DLY();
}

static void bb_stop(void) {
    bb_sda(0); BB_DLY();
    bb_scl(1); BB_DLY();
    bb_sda(1); BB_DLY();
}

static int bb_wbyte(uint8_t v) {
    for (int i = 0; i < 8; i++) {
        bb_sda((v >> 7) & 1);
        v <<= 1;
        BB_DLY();
        bb_scl(1); BB_DLY();
        bb_scl(0); BB_DLY();
    }
    bb_sda(1); BB_DLY();
    bb_scl(1); BB_DLY();
    int nack = gpio_get_level(BYOK_GPIO_LCD_SDA);
    bb_scl(0); BB_DLY();
    return nack;
}

static int bb_write(uint8_t addr7, uint8_t data) {
    bb_start();
    int n1 = bb_wbyte((uint8_t)(addr7 << 1));
    int n2 = bb_wbyte(data);
    bb_stop();
    return n1 | n2;
}

static inline void lcd_cmd(uint8_t b) {
    if (bb_write(LCD_ADDR_CMD, b) && s_err++ < 8) {
        ESP_LOGE(TAG, "cmd 0x%02x NACK", b);
    }
}

static inline void lcd_dat(uint8_t b) {
    if (bb_write(LCD_ADDR_DATA, b) && s_err++ < 8) {
        ESP_LOGE(TAG, "data 0x%02x NACK", b);
    }
}

static void set_window(int col0, int col1, int page0, int page1) {
    lcd_cmd(0x89);
    lcd_cmd(0xF8);
    lcd_cmd(0xF5); lcd_dat((uint8_t)(page0 + LCD_PAGE_OFFSET));
    lcd_cmd(0xF7); lcd_dat((uint8_t)(page1 + LCD_PAGE_OFFSET));
    lcd_cmd(0xF4); lcd_dat((uint8_t)col0);
    lcd_cmd(0xF6); lcd_dat((uint8_t)col1);
    lcd_cmd(0xF9);
    lcd_cmd(0x01);
}

static void pack_pages(const uint8_t *src, uint8_t *dst) {
    for (int page = 0; page < LCD_PAGES; page++) {
        int y0 = page * 8;
        for (int col = 0; col < BYOK_LCD_W; col++) {
            uint8_t b = 0;
            int byte_col = col >> 3;
            uint8_t mask = (uint8_t)(0x80u >> (col & 7));
            for (int bit = 0; bit < 8; bit++) {
                if (src[(y0 + bit) * BYOK_LCD_STRIDE + byte_col] & mask) {
                    b |= (uint8_t)(1u << bit);
                }
            }
            dst[page * BYOK_LCD_W + col] = (uint8_t)~b; // panel runs inverted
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

void byok_lcd_flush(void) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    pack_pages(s_fb, s_pages);

    bool dirty[LCD_PAGES];
    int ndirty = 0;
    for (int pg = 0; pg < LCD_PAGES; pg++) {
        dirty[pg] = !s_sent_valid ||
                    memcmp(&s_pages[pg * BYOK_LCD_W], &s_sent[pg * BYOK_LCD_W], BYOK_LCD_W) != 0;
        if (dirty[pg]) ndirty++;
    }
    if (ndirty > 0) {
        for (int pg = 0; pg < LCD_PAGES;) {
            if (!dirty[pg]) {
                pg++;
                continue;
            }
            int p1 = pg;
            while (p1 + 1 < LCD_PAGES && dirty[p1 + 1]) p1++;
            set_window(0, BYOK_LCD_W - 1, pg, p1);
            for (int i = pg * BYOK_LCD_W; i < (p1 + 1) * BYOK_LCD_W; i++) {
                lcd_dat(s_pages[i]);
            }
            pg = p1 + 1;
        }
        memcpy(s_sent, s_pages, LCD_PAGESZ);
        s_sent_valid = true;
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
    bb_bus_init();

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

    // Clear entire 20-page UC1611s RAM so outer margins remain light
    lcd_cmd(0x89); lcd_cmd(0xF8);
    lcd_cmd(0xF5); lcd_dat(0);   lcd_cmd(0xF7); lcd_dat(19);
    lcd_cmd(0xF4); lcd_dat(0);   lcd_cmd(0xF6); lcd_dat(239);
    lcd_cmd(0xF9); lcd_cmd(0x01);
    for (int i = 0; i < 20 * 240; i++) lcd_dat(0xFF);

    byok_lcd_clear(true);
    lcd_cmd(0xC9);
    lcd_dat(0xAD);
    byok_lcd_flush();
    ESP_LOGI(TAG, "UC1611s 240x80 LCD initialized (1/80 duty, VBIAS=0x%02X, bias=%s, err=%d)",
             s_contrast, byok_lcd_bias_str(s_bias_idx), s_err);
    return s_err ? -1 : 0;
}
