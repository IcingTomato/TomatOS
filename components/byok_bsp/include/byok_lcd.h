#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BYOK_LCD_W       240
#define BYOK_LCD_H       80
#define BYOK_LCD_STRIDE  (BYOK_LCD_W / 8)
#define BYOK_LCD_FBSIZE  (BYOK_LCD_STRIDE * BYOK_LCD_H)

#define BYOK_LCD_DEFAULT_CONTRAST 0x5A

int      byok_lcd_init(void);
uint8_t *byok_lcd_framebuffer(void);          // Row-major, MSB-left, 1 = ink (black), 0 = paper (white)
void     byok_lcd_clear(bool white);
void     byok_lcd_flush(void);                // Dirty-page incremental transfer
void     byok_lcd_set_contrast(uint8_t val);  // UC1611s VBIAS (0x10..0xF8, factory default 0x5A at 1/80 duty)
uint8_t  byok_lcd_get_contrast(void);
void     byok_lcd_set_bias(uint8_t bias_idx); // 0=1/5(0xE8), 1=1/10(0xE9), 2=1/11(0xEA), 3=1/12(0xEB)
uint8_t  byok_lcd_get_bias(void);
const char *byok_lcd_bias_str(uint8_t bias_idx);
void     byok_lcd_set_dark_mode(bool dark);
bool     byok_lcd_get_dark_mode(void);
