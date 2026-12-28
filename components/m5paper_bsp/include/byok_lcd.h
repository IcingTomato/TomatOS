#pragma once

#include <stdbool.h>
#include <stdint.h>

// M5Stack PaperMono-Lite 3.97" SSD1677 480x800 E-Ink Display
// Portrait default (480x800); dynamic 90-degree landscape rotation (800x480) supported at runtime!
#define M5P_PORTRAIT_W   480
#define M5P_PORTRAIT_H   800

// Dynamic active screen dimensions (480x800 portrait or 800x480 landscape)
int      m5p_lcd_width(void);
int      m5p_lcd_height(void);
int      m5p_lcd_stride(void);
bool     m5p_lcd_is_landscape(void);
void     m5p_lcd_set_landscape(bool landscape);

// Backwards-compatible macros resolve to live screen dimensions!
#define BYOK_LCD_W       (m5p_lcd_width())
#define BYOK_LCD_H       (m5p_lcd_height())
#define BYOK_LCD_STRIDE  (m5p_lcd_stride())
#define BYOK_LCD_FBSIZE  (480 * 800 / 8)

#define BYOK_LCD_DEFAULT_CONTRAST 0x5A

int      byok_lcd_init(void);
uint8_t *byok_lcd_framebuffer(void);          // Row-major, MSB-left, 1 = black ink, 0 = white paper
void     byok_lcd_clear(bool white);
void     byok_lcd_flush(void);                // Smart differential fast partial refresh (auto full clear every N flushes)
void     m5p_lcd_flush_full(void);            // Force clean full-screen OTP Mode 1 anti-ghosting refresh
void     m5p_lcd_sleep(void);                 // Put SSD1677 into deep sleep retaining screen image
void     byok_lcd_set_contrast(uint8_t val);  // Controls auto-full-refresh interval (0x10..0xF8)
uint8_t  byok_lcd_get_contrast(void);
void     byok_lcd_set_bias(uint8_t bias_idx); // Refresh speed preset: 0=Auto10, 1=Fast12, 2=Clean6, 3=AlwaysFull
uint8_t  byok_lcd_get_bias(void);
const char *byok_lcd_bias_str(uint8_t bias_idx);
void     byok_lcd_set_dark_mode(bool dark);
bool     byok_lcd_get_dark_mode(void);
