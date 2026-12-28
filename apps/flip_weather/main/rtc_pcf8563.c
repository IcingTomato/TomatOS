// PaperMono-Lite Onboard RX8130CE Hardware RTC (I2C1 0x32) implementing TomatOS rtc_pcf8563.h API
#include "rtc_pcf8563.h"
#include "byok_bsp.h"
#include "esp_log.h"
#include <sys/time.h>

static const char *TAG = "rx8130_rtc";

static inline uint8_t bcd2bin(uint8_t v) { return (uint8_t)(((v >> 4) * 10) + (v & 0x0F)); }
static inline uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static time_t utc_ymdhms_to_epoch(int y, int m, int d, int hh, int mm, int ss) {
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    long long days = (long long)era * 146097LL + (long long)doe - 719468LL;
    return (time_t)(days * 86400LL + hh * 3600LL + mm * 60LL + ss);
}

bool rtc_pcf8563_init(void) {
    return m5p_i2c_init() == ESP_OK;
}

bool rtc_pcf8563_read_utc(time_t *out_epoch) {
    if (!rtc_pcf8563_init()) return false;
    uint8_t flag = 0;
    if (m5p_i2c_read_reg(M5P_ADDR_RTC, 0x1D, &flag, 1) != ESP_OK) return false;
    // Bit 1 (VLF) = Voltage Low Flag -> clock uninitialized
    if (flag & 0x02) {
        ESP_LOGW(TAG, "RX8130 VLF flag set (clock needs NTP sync)");
        return false;
    }
    uint8_t buf[7] = {0};
    // RX8130 time registers 0x10..0x16: sec, min, hour, week(bitmask), day, month, year
    if (m5p_i2c_read_reg(M5P_ADDR_RTC, 0x10, buf, sizeof(buf)) != ESP_OK) return false;
    int sec = bcd2bin(buf[0] & 0x7F);
    int min = bcd2bin(buf[1] & 0x7F);
    int hr  = bcd2bin(buf[2] & 0x3F);
    int day = bcd2bin(buf[4] & 0x3F);
    int mon = bcd2bin(buf[5] & 0x1F);
    int yr  = 2000 + bcd2bin(buf[6]);
    if (yr < 2024 || yr > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hr > 23 || min > 59 || sec > 59) {
        return false;
    }
    time_t ep = utc_ymdhms_to_epoch(yr, mon, day, hr, min, sec);
    if (out_epoch) *out_epoch = ep;
    ESP_LOGI(TAG, "Read RX8130 UTC: %04d-%02d-%02d %02d:%02d:%02d", yr, mon, day, hr, min, sec);
    return true;
}

bool rtc_pcf8563_write_utc(time_t epoch) {
    if (!rtc_pcf8563_init()) return false;
    struct tm t;
    gmtime_r(&epoch, &t);
    int yr = t.tm_year + 1900;
    if (yr < 2000 || yr > 2099) return false;

    // Stop clock (STOP bit 6 of ctrl0 0x1E), write 0x10..0x16, clear VLF, restart
    m5p_i2c_bit_on(M5P_ADDR_RTC, 0x1E, 0x40);
    uint8_t pkt[8];
    pkt[0] = 0x10;
    pkt[1] = bin2bcd((uint8_t)t.tm_sec);
    pkt[2] = bin2bcd((uint8_t)t.tm_min);
    pkt[3] = bin2bcd((uint8_t)t.tm_hour);
    pkt[4] = (uint8_t)(1u << (t.tm_wday & 7));
    pkt[5] = bin2bcd((uint8_t)t.tm_mday);
    pkt[6] = bin2bcd((uint8_t)(t.tm_mon + 1));
    pkt[7] = bin2bcd((uint8_t)(yr - 2000));
    esp_err_t e = m5p_i2c_write_buf(M5P_ADDR_RTC, pkt, sizeof(pkt));
    m5p_i2c_bit_off(M5P_ADDR_RTC, 0x1D, 0x02); // Clear VLF
    m5p_i2c_bit_off(M5P_ADDR_RTC, 0x1E, 0x40); // Release STOP
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "Synced RX8130 UTC: %04d-%02d-%02d %02d:%02d:%02d",
                 yr, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    }
    return e == ESP_OK;
}
