#include "stock_net.h"
#include "byok_bsp.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "stock_net";

#define HTTP_BUF_MAX    (48 * 1024)

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} http_acc_t;

typedef struct {
    const char *symbol;
    const char *label;
} default_sym_t;

static const default_sym_t s_defaults[] = {
    {"000001.SS", "SSE"},
    {"399001.SZ", "SZSE"},
    {"^HSI",      "HSI"},
    {"^N225",     "NIKKEI"},
    {"^IXIC",     "NASDAQ"},
    {"^GSPC",     "S&P500"},
    {"^DJI",      "DOW"},
    {"GC=F",      "GOLD"},
    {"CL=F",      "OIL"},
    {"NVDA",      "NVDA"},
    {"AAPL",      "AAPL"},
    {"AMZN",      "AMZN"},
    {"MSFT",      "MSFT"},
    {"QCOM",      "QCOM"},
    {"AVGO",      "AVGO"},
};

static const char *RANGE_NAMES[STK_RANGE_COUNT]     = {"1D", "5D", "1M", "6M"};
static const char *RANGE_PARAM[STK_RANGE_COUNT]     = {"1d", "5d", "1mo", "6mo"};
static const char *INTERVAL_PARAM[STK_RANGE_COUNT]  = {"15m", "1h", "1d", "1d"};

static stock_state_t     s_state;
static int               s_refresh_sec = 30;
static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t      s_task = NULL;
static volatile bool     s_stop = false;
static volatile bool     s_wake = false;
static volatile int      s_prio_idx = 0;
static volatile int      s_req_range = STK_RANGE_1D;

const char *stock_range_name(stock_range_t r) {
    if (r < 0 || r >= STK_RANGE_COUNT) return "1D";
    return RANGE_NAMES[r];
}

static void write_default_config_if_missing(void) {
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(STOCKS_CONFIG_PATH, "rb");
    if (f) {
        fclose(f);
        return;
    }
    byok_sd_ensure_dirs();
    f = fopen(STOCKS_CONFIG_PATH, "wb");
    if (!f) return;
    static const char *DEF_JSON =
        "{\n"
        "  \"symbols\": [\n"
        "    {\"symbol\": \"000001.SS\", \"label\": \"SSE\"},\n"
        "    {\"symbol\": \"399001.SZ\", \"label\": \"SZSE\"},\n"
        "    {\"symbol\": \"^HSI\",      \"label\": \"HSI\"},\n"
        "    {\"symbol\": \"^N225\",     \"label\": \"NIKKEI\"},\n"
        "    {\"symbol\": \"^IXIC\",     \"label\": \"NASDAQ\"},\n"
        "    {\"symbol\": \"^GSPC\",     \"label\": \"S&P500\"},\n"
        "    {\"symbol\": \"^DJI\",      \"label\": \"DOW\"},\n"
        "    {\"symbol\": \"GC=F\",      \"label\": \"GOLD\"},\n"
        "    {\"symbol\": \"CL=F\",      \"label\": \"OIL\"},\n"
        "    {\"symbol\": \"NVDA\",      \"label\": \"NVDA\"},\n"
        "    {\"symbol\": \"AAPL\",      \"label\": \"AAPL\"},\n"
        "    {\"symbol\": \"AMZN\",      \"label\": \"AMZN\"},\n"
        "    {\"symbol\": \"MSFT\",      \"label\": \"MSFT\"},\n"
        "    {\"symbol\": \"QCOM\",      \"label\": \"QCOM\"},\n"
        "    {\"symbol\": \"AVGO\",      \"label\": \"AVGO\"}\n"
        "  ],\n"
        "  \"refresh_sec\": 30,\n"
        "  \"auto_cycle_sec\": 0\n"
        "}\n";
    fwrite(DEF_JSON, 1, strlen(DEF_JSON), f);
    fclose(f);
}

static void load_default_watchlist(void) {
    s_state.count = 0;
    int n = (int)(sizeof(s_defaults) / sizeof(s_defaults[0]));
    if (n > STOCK_MAX_ITEMS) n = STOCK_MAX_ITEMS;
    for (int i = 0; i < n; i++) {
        stock_quote_t *q = &s_state.items[s_state.count++];
        memset(q, 0, sizeof(*q));
        snprintf(q->symbol, sizeof(q->symbol), "%.15s", s_defaults[i].symbol);
        snprintf(q->label, sizeof(q->label), "%.11s", s_defaults[i].label);
    }
}

static void load_config(void) {
    s_refresh_sec = 30;
    s_state.auto_cycle_sec = 0;
    load_default_watchlist();

    write_default_config_if_missing();
    if (!byok_sd_is_mounted()) return;

    FILE *f = fopen(STOCKS_CONFIG_PATH, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0 && sz < 16384) {
        char *buf = malloc((size_t)sz + 1);
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, f);
            buf[rd] = 0;
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *jref = cJSON_GetObjectItem(root, "refresh_sec");
                cJSON *jcyc = cJSON_GetObjectItem(root, "auto_cycle_sec");
                cJSON *jsyms = cJSON_GetObjectItem(root, "symbols");
                if (cJSON_IsNumber(jref) && jref->valueint >= 10 && jref->valueint <= 600) {
                    s_refresh_sec = jref->valueint;
                }
                if (cJSON_IsNumber(jcyc) && jcyc->valueint >= 0 && jcyc->valueint <= 300) {
                    s_state.auto_cycle_sec = jcyc->valueint;
                }
                if (cJSON_IsArray(jsyms) && cJSON_GetArraySize(jsyms) > 0) {
                    int cnt = 0;
                    cJSON *el = NULL;
                    cJSON_ArrayForEach(el, jsyms) {
                        if (cnt >= STOCK_MAX_ITEMS) break;
                        const char *sym = NULL;
                        const char *lbl = NULL;
                        if (cJSON_IsString(el) && el->valuestring[0]) {
                            sym = el->valuestring;
                            lbl = el->valuestring;
                        } else if (cJSON_IsObject(el)) {
                            cJSON *js = cJSON_GetObjectItem(el, "symbol");
                            cJSON *jl = cJSON_GetObjectItem(el, "label");
                            if (cJSON_IsString(js) && js->valuestring[0]) sym = js->valuestring;
                            if (cJSON_IsString(jl) && jl->valuestring[0]) lbl = jl->valuestring;
                        }
                        if (!sym) continue;
                        stock_quote_t *q = &s_state.items[cnt++];
                        memset(q, 0, sizeof(*q));
                        snprintf(q->symbol, sizeof(q->symbol), "%.15s", sym);
                        snprintf(q->label, sizeof(q->label), "%.11s", lbl ? lbl : sym);
                    }
                    if (cnt > 0) s_state.count = cnt;
                }
                cJSON_Delete(root);
            }
            free(buf);
        }
    }
    fclose(f);
}

static esp_err_t http_ev_cb(esp_http_client_event_t *evt) {
    http_acc_t *acc = (http_acc_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && acc && evt->data && evt->data_len > 0) {
        size_t avail = (acc->cap > acc->len + 1) ? (acc->cap - acc->len - 1) : 0;
        size_t take = ((size_t)evt->data_len < avail) ? (size_t)evt->data_len : avail;
        if (take > 0) {
            memcpy(acc->buf + acc->len, evt->data, take);
            acc->len += take;
            acc->buf[acc->len] = '\0';
        }
    }
    return ESP_OK;
}

static bool http_get_to_buf(const char *url, char *buf, size_t cap, size_t *out_len, int timeout_ms) {
    if (!url || !buf || cap < 64) return false;
    http_acc_t acc = {.buf = buf, .cap = cap, .len = 0};
    buf[0] = '\0';
    bool is_https = (strncmp(url, "https://", 8) == 0);

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_ev_cb,
        .user_data = &acc,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .user_agent = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36",
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;
    esp_http_client_set_header(cli, "Accept", "application/json,*/*");
    esp_http_client_set_header(cli, "Accept-Encoding", "identity");

    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);

    if (out_len) *out_len = acc.len;
    if (err != ESP_OK || status != 200 || acc.len == 0) {
        ESP_LOGW(TAG, "GET %s fail: err=%d http=%d len=%u", url, (int)err, status, (unsigned)acc.len);
        return false;
    }
    return true;
}

static void url_encode_symbol(const char *sym, char *out, size_t out_sz) {
    size_t j = 0;
    for (size_t i = 0; sym[i] && j + 4 < out_sz; i++) {
        unsigned char c = (unsigned char)sym[i];
        if (isalnum(c) || c == '-' || c == '.' || c == '_') {
            out[j++] = (char)c;
        } else {
            snprintf(out + j, out_sz - j, "%%%02X", c);
            j += 3;
        }
    }
    out[j] = '\0';
}

static bool fetch_yahoo_quote(const char *symbol, stock_range_t rng,
                              char *buf, size_t cap, stock_quote_t *dst) {
    char enc[48];
    url_encode_symbol(symbol, enc, sizeof(enc));

    char url[192];
    size_t len = 0;
    snprintf(url, sizeof(url),
             "https://query1.finance.yahoo.com/v8/finance/chart/%s?interval=%s&range=%s",
             enc, INTERVAL_PARAM[rng], RANGE_PARAM[rng]);
    bool ok = http_get_to_buf(url, buf, cap, &len, 8000);
    if (!ok && !s_stop) {
        snprintf(url, sizeof(url),
                 "https://query2.finance.yahoo.com/v8/finance/chart/%s?interval=%s&range=%s",
                 enc, INTERVAL_PARAM[rng], RANGE_PARAM[rng]);
        ok = http_get_to_buf(url, buf, cap, &len, 8000);
    }
    if (!ok) return false;

    cJSON *root = cJSON_Parse(buf);
    if (!root) return false;

    bool parsed = false;
    cJSON *chart = cJSON_GetObjectItem(root, "chart");
    cJSON *res_arr = chart ? cJSON_GetObjectItem(chart, "result") : NULL;
    cJSON *res = (cJSON_IsArray(res_arr) && cJSON_GetArraySize(res_arr) > 0)
                     ? cJSON_GetArrayItem(res_arr, 0) : NULL;
    cJSON *meta = res ? cJSON_GetObjectItem(res, "meta") : NULL;

    if (meta) {
        cJSON *jp = cJSON_GetObjectItem(meta, "regularMarketPrice");
        cJSON *jpc = cJSON_GetObjectItem(meta, "chartPreviousClose");
        if (!cJSON_IsNumber(jpc)) jpc = cJSON_GetObjectItem(meta, "previousClose");
        cJSON *jhi = cJSON_GetObjectItem(meta, "regularMarketDayHigh");
        cJSON *jlo = cJSON_GetObjectItem(meta, "regularMarketDayLow");
        cJSON *jvol = cJSON_GetObjectItem(meta, "regularMarketVolume");
        cJSON *jcur = cJSON_GetObjectItem(meta, "currency");
        cJSON *jname = cJSON_GetObjectItem(meta, "shortName");

        if (cJSON_IsNumber(jp)) {
            dst->price = jp->valuedouble;
            dst->prev_close = cJSON_IsNumber(jpc) ? jpc->valuedouble : dst->price;
            dst->change = dst->price - dst->prev_close;
            dst->change_pct = (dst->prev_close > 1e-6) ? (dst->change * 100.0 / dst->prev_close) : 0.0;
            dst->day_high = cJSON_IsNumber(jhi) ? jhi->valuedouble : dst->price;
            dst->day_low = cJSON_IsNumber(jlo) ? jlo->valuedouble : dst->price;
            dst->volume = cJSON_IsNumber(jvol) ? jvol->valuedouble : 0.0;
            if (cJSON_IsString(jcur) && jcur->valuestring[0]) {
                snprintf(dst->currency, sizeof(dst->currency), "%.5s", jcur->valuestring);
            }
            if (cJSON_IsString(jname) && jname->valuestring[0]) {
                snprintf(dst->short_name, sizeof(dst->short_name), "%.23s", jname->valuestring);
            }
            dst->valid = true;
            dst->from_fallback = false;
            dst->candle_range = rng;
            dst->updated_ms = esp_timer_get_time() / 1000LL;
            parsed = true;
        }
    }

    // Extract OHLC candles (downsampling cleanly into <= STOCK_MAX_CANDLES buckets)
    cJSON *inds = res ? cJSON_GetObjectItem(res, "indicators") : NULL;
    cJSON *q_arr = inds ? cJSON_GetObjectItem(inds, "quote") : NULL;
    cJSON *q0 = (cJSON_IsArray(q_arr) && cJSON_GetArraySize(q_arr) > 0)
                    ? cJSON_GetArrayItem(q_arr, 0) : NULL;
    if (parsed && q0) {
        cJSON *jo = cJSON_GetObjectItem(q0, "open");
        cJSON *jh = cJSON_GetObjectItem(q0, "high");
        cJSON *jl = cJSON_GetObjectItem(q0, "low");
        cJSON *jc = cJSON_GetObjectItem(q0, "close");
        int raw_n = cJSON_IsArray(jc) ? cJSON_GetArraySize(jc) : 0;

        // Collect all non-null raw candles into a small stack/heap array
        stock_candle_t *raw = (raw_n > 0 && raw_n <= 512)
                                  ? calloc((size_t)raw_n, sizeof(stock_candle_t)) : NULL;
        int valid_n = 0;
        if (raw) {
            for (int i = 0; i < raw_n; i++) {
                cJSON *vc = cJSON_GetArrayItem(jc, i);
                if (!cJSON_IsNumber(vc)) continue;
                float c = (float)vc->valuedouble;
                cJSON *vo = cJSON_IsArray(jo) ? cJSON_GetArrayItem(jo, i) : NULL;
                cJSON *vh = cJSON_IsArray(jh) ? cJSON_GetArrayItem(jh, i) : NULL;
                cJSON *vl = cJSON_IsArray(jl) ? cJSON_GetArrayItem(jl, i) : NULL;
                float o = cJSON_IsNumber(vo) ? (float)vo->valuedouble : c;
                float h = cJSON_IsNumber(vh) ? (float)vh->valuedouble : fmaxf(o, c);
                float l = cJSON_IsNumber(vl) ? (float)vl->valuedouble : fminf(o, c);
                raw[valid_n++] = (stock_candle_t){o, h, l, c};
            }

            if (valid_n > 0) {
                if (valid_n <= STOCK_MAX_CANDLES) {
                    memcpy(dst->candles, raw, sizeof(stock_candle_t) * (size_t)valid_n);
                    dst->candle_count = valid_n;
                } else {
                    for (int b = 0; b < STOCK_MAX_CANDLES; b++) {
                        int i0 = (b * valid_n) / STOCK_MAX_CANDLES;
                        int i1 = ((b + 1) * valid_n) / STOCK_MAX_CANDLES;
                        if (i1 <= i0) i1 = i0 + 1;
                        if (i1 > valid_n) i1 = valid_n;
                        stock_candle_t agg = raw[i0];
                        for (int k = i0 + 1; k < i1; k++) {
                            if (raw[k].high > agg.high) agg.high = raw[k].high;
                            if (raw[k].low < agg.low) agg.low = raw[k].low;
                            agg.close = raw[k].close;
                        }
                        dst->candles[b] = agg;
                    }
                    dst->candle_count = STOCK_MAX_CANDLES;
                }
            }
            free(raw);
        }
    }

    cJSON_Delete(root);

    // On weekends/holidays, futures (GC=F, CL=F) return 0 intraday candles on range=1d;
    // transparently backfill candles from 5d while preserving exact 1D quote & % change!
    if (parsed && rng == STK_RANGE_1D && dst->candle_count < 2 && !s_stop) {
        stock_quote_t tmp = *dst;
        if (fetch_yahoo_quote(symbol, STK_RANGE_5D, buf, cap, &tmp) && tmp.candle_count >= 2) {
            memcpy(dst->candles, tmp.candles, sizeof(dst->candles));
            dst->candle_count = tmp.candle_count;
            dst->candle_range = STK_RANGE_1D;
        }
    }
    return parsed;
}

// Convert Yahoo symbol to Tencent qt.gtimg.cn fallback key (US / HK / SH / SZ)
static bool to_tencent_key(const char *sym, char *out, size_t out_sz, const char **out_cur) {
    size_t n = strlen(sym);
    if (n > 3 && strcasecmp(sym + n - 3, ".SS") == 0) {
        snprintf(out, out_sz, "s_sh%.*s", (int)(n - 3), sym);
        *out_cur = "CNY";
        return true;
    }
    if (n > 3 && strcasecmp(sym + n - 3, ".SZ") == 0) {
        snprintf(out, out_sz, "s_sz%.*s", (int)(n - 3), sym);
        *out_cur = "CNY";
        return true;
    }
    if (n > 3 && strcasecmp(sym + n - 3, ".HK") == 0) {
        long num = strtol(sym, NULL, 10);
        if (num > 0) {
            snprintf(out, out_sz, "s_hk%05ld", num);
            *out_cur = "HKD";
            return true;
        }
    }
    // Plain alpha US ticker (e.g. NVDA, AAPL, TSLA)
    bool alpha = (n >= 1 && n <= 6);
    for (size_t i = 0; i < n && alpha; i++) {
        if (!isalpha((unsigned char)sym[i])) alpha = false;
    }
    if (alpha) {
        snprintf(out, out_sz, "s_us%s", sym);
        *out_cur = "USD";
        return true;
    }
    return false;
}

static bool fetch_tencent_fallback(const char *symbol, char *buf, size_t cap, stock_quote_t *dst) {
    char qk[24];
    const char *cur = "USD";
    if (!to_tencent_key(symbol, qk, sizeof(qk), &cur)) return false;

    char url[96];
    snprintf(url, sizeof(url), "http://qt.gtimg.cn/q=%s", qk);
    size_t len = 0;
    if (!http_get_to_buf(url, buf, cap, &len, 5000)) return false;

    char *q1 = strchr(buf, '"');
    if (!q1) return false;
    q1++;
    char *q2 = strchr(q1, '"');
    if (q2) *q2 = '\0';

    // Fields separated by '~': [0]=mkt [1]=name [2]=code [3]=price [4]=chg [5]=chg_pct
    const char *fields[8] = {0};
    int nf = 0;
    char *p = q1;
    while (p && nf < 8) {
        fields[nf++] = p;
        char *sep = strchr(p, '~');
        if (!sep) break;
        *sep = '\0';
        p = sep + 1;
    }
    if (nf < 6) return false;

    double price = strtod(fields[3], NULL);
    double chg = strtod(fields[4], NULL);
    double pct = strtod(fields[5], NULL);
    if (price <= 0.0) return false;

    dst->price = price;
    dst->change = chg;
    dst->change_pct = pct;
    dst->prev_close = price - chg;
    if (dst->day_high <= 0.0 || price > dst->day_high) dst->day_high = price;
    if (dst->day_low <= 0.0 || price < dst->day_low) dst->day_low = price;
    snprintf(dst->currency, sizeof(dst->currency), "%.5s", cur);
    dst->valid = true;
    dst->from_fallback = true;
    dst->updated_ms = esp_timer_get_time() / 1000LL;

    // Append point to mini chart if no Yahoo candles present
    if (dst->candle_count == 0) {
        dst->candles[0] = (stock_candle_t){(float)dst->prev_close, (float)fmax(dst->prev_close, price),
                                           (float)fmin(dst->prev_close, price), (float)price};
        dst->candle_count = 1;
    }
    return true;
}

static void set_status(const char *msg, bool fetching, int fidx) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.fetching = fetching;
    s_state.fetching_idx = fidx;
    s_state.wifi_online = byok_wifi_is_connected();
    if (msg) snprintf(s_state.status, sizeof(s_state.status), "%s", msg);
    if (s_lock) xSemaphoreGive(s_lock);
}

static bool fetch_one_index(int idx, stock_range_t rng, char *http_buf) {
    if (idx < 0 || idx >= s_state.count) return false;

    stock_quote_t work;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    work = s_state.items[idx];
    s_state.fetching = true;
    s_state.fetching_idx = idx;
    snprintf(s_state.status, sizeof(s_state.status), "Sync %s...", work.label);
    if (s_lock) xSemaphoreGive(s_lock);

    bool ok = fetch_yahoo_quote(work.symbol, rng, http_buf, HTTP_BUF_MAX, &work);
    if (!ok && !s_stop) {
        ok = fetch_tencent_fallback(work.symbol, http_buf, HTTP_BUF_MAX, &work);
    }

    if (ok) {
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.items[idx] = work;
        s_state.range = rng;
        s_state.seq++;
        if (s_lock) xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "%s (%s): %.2f (%+.2f%%) candles=%d%s",
                 work.symbol, stock_range_name(rng), work.price, work.change_pct,
                 work.candle_count, work.from_fallback ? " [QT]" : "");
    }
    return ok;
}

static void stock_worker_task(void *arg) {
    (void)arg;
    char *http_buf = heap_caps_malloc(HTTP_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!http_buf) {
        set_status("No PSRAM", false, -1);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    set_status("Wi-Fi...", true, -1);
    if (byok_wifi_init() == ESP_OK) {
        char ssid[33] = {0};
        if (byok_wifi_autoconnect(14000, ssid, sizeof(ssid)) == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi online: %s", ssid);
        } else {
            set_status("No Wi-Fi", false, -1);
        }
    }

    while (!s_stop) {
        if (!byok_wifi_is_connected()) {
            set_status("Reconnecting...", true, -1);
            char ssid[33] = {0};
            byok_wifi_autoconnect(10000, ssid, sizeof(ssid));
            if (!byok_wifi_is_connected()) {
                set_status("Wi-Fi Offline", false, -1);
                for (int w = 0; w < 50 && !s_stop && !s_wake; w++) vTaskDelay(pdMS_TO_TICKS(100));
                s_wake = false;
                continue;
            }
        }

        stock_range_t rng = (stock_range_t)s_req_range;
        int start_idx = s_prio_idx;
        if (start_idx < 0 || start_idx >= s_state.count) start_idx = 0;

        int ok_cnt = 0;
        for (int step = 0; step < s_state.count && !s_stop; step++) {
            // If user changed timeframe or jumped to an un-fetched priority symbol, restart pass!
            if ((stock_range_t)s_req_range != rng) {
                rng = (stock_range_t)s_req_range;
                step = -1;
                start_idx = s_prio_idx;
                continue;
            }
            int idx = (start_idx + step) % s_state.count;
            if (fetch_one_index(idx, rng, http_buf)) ok_cnt++;

            // Polite pause between symbols to stay friendly with free endpoints
            for (int d = 0; d < 3 && !s_stop; d++) vTaskDelay(pdMS_TO_TICKS(50));
        }

        if (s_stop) break;
        set_status(ok_cnt > 0 ? "LIVE" : "Feed Error", false, -1);

        int wait_ticks = s_refresh_sec * 10;
        if (wait_ticks < 100) wait_ticks = 100;
        s_wake = false;
        int last_prio = s_prio_idx;
        for (int w = 0; w < wait_ticks && !s_stop && !s_wake; w++) {
            // Wake early if user jumps to a symbol missing data for current range
            int p = s_prio_idx;
            if (p != last_prio && p >= 0 && p < s_state.count) {
                last_prio = p;
                bool need = false;
                if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
                need = (!s_state.items[p].valid || s_state.items[p].candle_range != (stock_range_t)s_req_range);
                if (s_lock) xSemaphoreGive(s_lock);
                if (need) break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        s_wake = false;
    }

    free(http_buf);
    s_task = NULL;
    vTaskDelete(NULL);
}

void stock_net_start(stock_range_t init_range) {
    memset(&s_state, 0, sizeof(s_state));
    load_config();
    if (init_range < 0 || init_range >= STK_RANGE_COUNT) init_range = STK_RANGE_1D;
    s_req_range = (int)init_range;
    s_state.range = init_range;
    s_state.fetching_idx = -1;
    snprintf(s_state.status, sizeof(s_state.status), "Starting...");

    s_lock = xSemaphoreCreateMutex();
    s_stop = false;
    s_wake = false;
    xTaskCreatePinnedToCore(stock_worker_task, "stock_net", 8192, NULL, 4, &s_task, 0);
}

void stock_net_stop(void) {
    s_stop = true;
    s_wake = true;
    for (int i = 0; i < 40 && s_task != NULL; i++) vTaskDelay(pdMS_TO_TICKS(50));
    byok_wifi_deinit();
}

void stock_net_get_state(stock_state_t *out) {
    if (!out) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    out->wifi_online = byok_wifi_is_connected();
    if (s_lock) xSemaphoreGive(s_lock);
}

void stock_net_set_priority(int idx) {
    if (idx < 0 || idx >= s_state.count) return;
    s_prio_idx = idx;
}

void stock_net_set_range(stock_range_t r) {
    if (r < 0 || r >= STK_RANGE_COUNT) return;
    s_req_range = (int)r;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.range = r;
    if (s_lock) xSemaphoreGive(s_lock);
    s_wake = true;
}

void stock_net_trigger_refresh(void) {
    s_wake = true;
}
