#pragma once

#include <stdbool.h>
#include <time.h>

// Onboard PCF8563 RTC on BYOK B01 (I2C_NUM_1: SDA=GPIO8, SCL=GPIO9, addr=0x51)
bool rtc_pcf8563_init(void);
bool rtc_pcf8563_read_utc(time_t *out_epoch);
bool rtc_pcf8563_write_utc(time_t epoch);
