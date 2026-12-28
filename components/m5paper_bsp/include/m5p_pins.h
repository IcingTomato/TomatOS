#pragma once

// Verified M5Stack PaperMono-Lite (C153-Lite) Hardware Pin Map
// SoC: ESP32-S3R8 (16 MB Flash, 8 MB Octal PSRAM)

// Internal System I2C Bus (M5PM1 @ 0x6E, M5IOE1 @ 0x4F, FT6336G @ 0x38, RX8130 @ 0x32, BMI270 @ 0x68)
#define M5P_I2C_PORT            I2C_NUM_1
#define M5P_GPIO_I2C_SDA        47
#define M5P_GPIO_I2C_SCL        48

#define M5P_ADDR_PM1            0x6E
#define M5P_ADDR_IOE1           0x4F
#define M5P_ADDR_TOUCH          0x38
#define M5P_ADDR_RTC            0x32
#define M5P_ADDR_IMU            0x68

// SSD1677 3.97" 480x800 4-Gray E-Ink Display (SPI2)
#define M5P_GPIO_EPD_MOSI       14
#define M5P_GPIO_EPD_SCLK       15
#define M5P_GPIO_EPD_CS         16
#define M5P_GPIO_EPD_DC         17
#define M5P_GPIO_EPD_BUSY       18

// Capacitive Touch Panel (FT6336G)
#define M5P_GPIO_TOUCH_INT      4

// Physical Side Keys (Active LOW, internal pull-up)
#define M5P_GPIO_BTN_A          2   // KEY1 (Up / Prev)
#define M5P_GPIO_BTN_B          3   // KEY2 (Down / Next)

// MicroSD Card (4-bit SDMMC)
#define M5P_GPIO_SD_D3          8
#define M5P_GPIO_SD_D2          9
#define M5P_GPIO_SD_D1          10
#define M5P_GPIO_SD_D0          11
#define M5P_GPIO_SD_CMD         12
#define M5P_GPIO_SD_CLK         13

// M5IOE1 (0x4F) 0-based pin indices (P1=0 .. P14=13)
#define M5P_IOE_TF_DET          0   // P1:  MicroSD card detect (LOW = inserted)
#define M5P_IOE_EPD_EN          2   // P3:  EPD 3.3V power enable (HIGH = on)
#define M5P_IOE_EPD_RST         4   // P5:  EPD hardware reset (active LOW)
#define M5P_IOE_TOUCH_RST       5   // P6:  FT6336G hardware reset (active LOW)
#define M5P_IOE_RGB_GREEN       7   // P8:  Green LED (PWM_CH2)
#define M5P_IOE_RGB_BLUE        8   // P9:  Blue LED (PWM_CH1)
#define M5P_IOE_PDM_EN          11  // P12: PDM Mic power
#define M5P_IOE_TOUCH_EN        12  // P13: FT6336G Capacitive Touch 3.3V power enable (HIGH = on!)
#define M5P_IOE_TF_EN           13  // P14: MicroSD power enable (HIGH = on)
