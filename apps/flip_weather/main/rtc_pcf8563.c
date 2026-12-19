#include "rtc_pcf8563.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include <sys/time.h>

static const char *TAG = "pcf8563";

#define PCF8563_I2C_PORT I2C_NUM_1
#define PCF8563_SDA_GPIO 8
#define PCF8563_SCL_GPIO 9
#define PCF8563_ADDR     0x51

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;

static inline uint8_t bcd2bin(uint8_t v) { return (uint8_t)(((v >> 4) * 10) + (v & 0x0F)); }
static inline uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

// Civil date (UTC) -> Unix epoch seconds (Howard Hinnant algorithm, TZ-independent)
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
    if (s_dev) return true;
    i2c_master_bus_config_t bcfg = {
        .i2c_port = PCF8563_I2C_PORT,
        .sda_io_num = PCF8563_SDA_GPIO,
        .scl_io_num = PCF8563_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bcfg, &s_bus) != ESP_OK) {
        ESP_LOGW(TAG, "I2C1 bus init skipped");
        return false;
    }
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PCF8563_ADDR,
        .scl_speed_hz = 100000,
    };
    if (i2c_master_bus_add_device(s_bus, &dcfg, &s_dev) != ESP_OK) {
        ESP_LOGW(TAG, "PCF8563 add device failed");
        s_dev = NULL;
        return false;
    }
    return true;
}

bool rtc_pcf8563_read_utc(time_t *out_epoch) {
    if (!s_dev && !rtc_pcf8563_init()) return false;
    uint8_t reg = 0x02;
    uint8_t buf[7] = {0};
    if (i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf), 100) != ESP_OK) {
        return false;
    }
    // Bit 7 of VL_seconds (0x02) = Voltage Low (clock integrity not guaranteed)
    if (buf[0] & 0x80) {
        ESP_LOGW(TAG, "PCF8563 VL flag set (time uninitialized)");
        return false;
    }
    int sec = bcd2bin(buf[0] & 0x7F);
    int min = bcd2bin(buf[1] & 0x7F);
    int hr  = bcd2bin(buf[2] & 0x3F);
    int day = bcd2bin(buf[3] & 0x3F);
    int mon = bcd2bin(buf[5] & 0x1F);
    int yr  = 2000 + bcd2bin(buf[6]);
    if (yr < 2024 || yr > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hr > 23 || min > 59 || sec > 59) {
        return false;
    }
    time_t ep = utc_ymdhms_to_epoch(yr, mon, day, hr, min, sec);
    if (out_epoch) *out_epoch = ep;
    ESP_LOGI(TAG, "Read PCF8563 UTC: %04d-%02d-%02d %02d:%02d:%02d", yr, mon, day, hr, min, sec);
    return true;
}

bool rtc_pcf8563_write_utc(time_t epoch) {
    if (!s_dev && !rtc_pcf8563_init()) return false;
    struct tm t;
    gmtime_r(&epoch, &t);
    int yr = t.tm_year + 1900;
    if (yr < 2000 || yr > 2099) return false;
    uint8_t pkt[8];
    pkt[0] = 0x02; // start register
    pkt[1] = bin2bcd((uint8_t)t.tm_sec) & 0x7F; // clear VL bit
    pkt[2] = bin2bcd((uint8_t)t.tm_min);
    pkt[3] = bin2bcd((uint8_t)t.tm_hour);
    pkt[4] = bin2bcd((uint8_t)t.tm_mday);
    pkt[5] = (uint8_t)(t.tm_wday & 0x07);
    pkt[6] = bin2bcd((uint8_t)(t.tm_mon + 1));
    pkt[7] = bin2bcd((uint8_t)(yr - 2000));
    esp_err_t e = i2c_master_transmit(s_dev, pkt, sizeof(pkt), 100);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "Synced PCF8563 UTC: %04d-%02d-%02d %02d:%02d:%02d",
                 yr, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    }
    return e == ESP_OK;
}
