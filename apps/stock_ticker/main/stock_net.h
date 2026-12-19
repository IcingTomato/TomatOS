#pragma once

#include <stdbool.h>
#include <stdint.h>

#define STOCKS_CONFIG_PATH  "/sdcard/config/stocks.json"
#define STOCK_MAX_ITEMS     16
#define STOCK_MAX_CANDLES   48

typedef enum {
    STK_RANGE_1D = 0,
    STK_RANGE_5D = 1,
    STK_RANGE_1M = 2,
    STK_RANGE_6M = 3,
    STK_RANGE_COUNT = 4,
} stock_range_t;

typedef struct {
    float open;
    float high;
    float low;
    float close;
} stock_candle_t;

typedef struct {
    char           symbol[16];     // Yahoo symbol e.g. NVDA, 0700.HK, 600519.SS, ^IXIC, BTC-USD
    char           label[12];      // Short display ticker e.g. NVDA, TENCENT, MAOTAI, BTC
    char           short_name[24]; // Company/asset name from API
    char           currency[6];    // USD, HKD, CNY
    double         price;
    double         prev_close;
    double         change;
    double         change_pct;
    double         day_high;
    double         day_low;
    double         volume;
    stock_candle_t candles[STOCK_MAX_CANDLES];
    int            candle_count;
    stock_range_t  candle_range;
    bool           valid;
    bool           from_fallback;
    int64_t        updated_ms;
} stock_quote_t;

typedef struct {
    stock_quote_t items[STOCK_MAX_ITEMS];
    int           count;
    int           auto_cycle_sec;  // From config (overridable in UI)
    stock_range_t range;
    char          status[32];
    bool          wifi_online;
    bool          fetching;
    int           fetching_idx;
    uint32_t      seq;
} stock_state_t;

const char *stock_range_name(stock_range_t r);

void stock_net_start(stock_range_t init_range);
void stock_net_stop(void);
void stock_net_get_state(stock_state_t *out);
void stock_net_set_priority(int idx);
void stock_net_set_range(stock_range_t r);
void stock_net_trigger_refresh(void);
