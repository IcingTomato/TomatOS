#include "weather_net.h"
#include "rtc_pcf8563.h"
#include "byok_bsp.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "weather_net";

#define WX_NVS_NS "byok_wx"

typedef struct {
    char   city[32];
    double lat;
    double lon;
    bool   has_coords;
    bool   has_tz_override;
    int    tz_offset_sec;
    int    sync_interval_min;
    char   ntp_server[48];
    bool   use_fahrenheit;
} wx_cfg_t;

static wx_cfg_t          s_cfg;
static weather_state_t   s_state;
static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t      s_task = NULL;
static volatile bool     s_stop = false;
static volatile bool     s_manual_req = false;

static void state_set_status(const char *msg, bool syncing) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.syncing = syncing;
    s_state.wifi_online = byok_wifi_is_connected();
    if (msg) snprintf(s_state.status, sizeof(s_state.status), "%s", msg);
    if (s_lock) xSemaphoreGive(s_lock);
}

void weather_net_get_state(weather_state_t *out) {
    if (!out) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    out->wifi_online = byok_wifi_is_connected();
    if (s_lock) xSemaphoreGive(s_lock);
}

static void save_wx_nvs_cache(void) {
    nvs_handle_t h;
    if (nvs_open(WX_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "state", &s_state, sizeof(s_state));
    nvs_commit(h);
    nvs_close(h);
}

static void load_wx_nvs_cache(void) {
    nvs_handle_t h;
    if (nvs_open(WX_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    weather_state_t tmp;
    size_t n = sizeof(tmp);
    if (nvs_get_blob(h, "state", &tmp, &n) == ESP_OK && n == sizeof(tmp) && tmp.valid) {
        s_state = tmp;
        s_state.syncing = false;
        s_state.wifi_online = false;
        snprintf(s_state.status, sizeof(s_state.status), "Cached");
    }
    nvs_close(h);
}

static void write_default_config_if_missing(void) {
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(WEATHER_CONFIG_PATH, "rb");
    if (f) {
        fclose(f);
        return;
    }
    byok_sd_ensure_dirs();
    f = fopen(WEATHER_CONFIG_PATH, "wb");
    if (!f) return;
    static const char *DEF_JSON =
        "{\n"
        "  \"city\": \"auto\",\n"
        "  \"lat\": 0,\n"
        "  \"lon\": 0,\n"
        "  \"tz_offset_min\": 480,\n"
        "  \"sync_interval_min\": 30,\n"
        "  \"ntp_server\": \"ntp.aliyun.com\",\n"
        "  \"units\": \"C\"\n"
        "}\n";
    fwrite(DEF_JSON, 1, strlen(DEF_JSON), f);
    fclose(f);
}

static void load_config(void) {
    memset(&s_cfg, 0, sizeof(s_cfg));
    snprintf(s_cfg.city, sizeof(s_cfg.city), "auto");
    s_cfg.tz_offset_sec = 8 * 3600; // Default UTC+8
    s_cfg.sync_interval_min = 30;
    snprintf(s_cfg.ntp_server, sizeof(s_cfg.ntp_server), "ntp.aliyun.com");

    write_default_config_if_missing();
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(WEATHER_CONFIG_PATH, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0 && sz < 8192) {
        char *buf = malloc((size_t)sz + 1);
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, f);
            buf[rd] = 0;
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *jc = cJSON_GetObjectItem(root, "city");
                cJSON *jlat = cJSON_GetObjectItem(root, "lat");
                cJSON *jlon = cJSON_GetObjectItem(root, "lon");
                cJSON *jtz = cJSON_GetObjectItem(root, "tz_offset_min");
                cJSON *jint = cJSON_GetObjectItem(root, "sync_interval_min");
                cJSON *jntp = cJSON_GetObjectItem(root, "ntp_server");
                cJSON *ju = cJSON_GetObjectItem(root, "units");
                if (cJSON_IsString(jc) && jc->valuestring[0]) {
                    snprintf(s_cfg.city, sizeof(s_cfg.city), "%.31s", jc->valuestring);
                }
                if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon) &&
                    (fabs(jlat->valuedouble) > 0.001 || fabs(jlon->valuedouble) > 0.001)) {
                    s_cfg.lat = jlat->valuedouble;
                    s_cfg.lon = jlon->valuedouble;
                    s_cfg.has_coords = true;
                }
                if (cJSON_IsNumber(jtz)) {
                    s_cfg.tz_offset_sec = (int)(jtz->valuedouble * 60.0);
                    s_cfg.has_tz_override = true;
                }
                if (cJSON_IsNumber(jint) && jint->valueint >= 5 && jint->valueint <= 720) {
                    s_cfg.sync_interval_min = jint->valueint;
                }
                if (cJSON_IsString(jntp) && jntp->valuestring[0]) {
                    snprintf(s_cfg.ntp_server, sizeof(s_cfg.ntp_server), "%.47s", jntp->valuestring);
                }
                if (cJSON_IsString(ju) && (ju->valuestring[0] == 'F' || ju->valuestring[0] == 'f')) {
                    s_cfg.use_fahrenheit = true;
                }
                cJSON_Delete(root);
            }
            free(buf);
        }
    }
    fclose(f);
}

// Simple HTTP GET into caller buffer
static int http_get_text(const char *url, char *out, size_t max_len) {
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 7000,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return -1;
    esp_err_t e = esp_http_client_open(cli, 0);
    if (e != ESP_OK) {
        esp_http_client_cleanup(cli);
        return -1;
    }
    esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    size_t total = 0;
    if (status == 200) {
        while (total + 1 < max_len) {
            int rd = esp_http_client_read(cli, out + total, (int)(max_len - 1 - total));
            if (rd <= 0) break;
            total += (size_t)rd;
        }
    }
    out[total] = 0;
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return (status == 200 && total > 0) ? (int)total : -1;
}

static void url_encode_simple(const char *src, char *dst, size_t dst_sz) {
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 4 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            dst[o++] = (char)c;
        } else if (c == ' ') {
            dst[o++] = '%'; dst[o++] = '2'; dst[o++] = '0';
        } else {
            dst[o++] = '%';
            dst[o++] = HEX[(c >> 4) & 0xF];
            dst[o++] = HEX[c & 0xF];
        }
    }
    dst[o] = 0;
}

static bool do_sntp_sync(void) {
    state_set_status("NTP sync...", true);
    if (esp_sntp_enabled()) esp_sntp_stop();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, s_cfg.ntp_server[0] ? s_cfg.ntp_server : "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_setservername(2, "pool.ntp.org");
    esp_sntp_init();

    bool ok = false;
    for (int i = 0; i < 40 && !s_stop; i++) {
        if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    time_t now = 0;
    time(&now);
    if (now > 1704067200) { // > 2024-01-01
        ok = true;
        rtc_pcf8563_write_utc(now);
    }
    esp_sntp_stop();
    return ok;
}

static bool resolve_location(double *out_lat, double *out_lon, char *out_city, size_t city_sz, int *out_tz_sec) {
    if (s_cfg.has_coords) {
        *out_lat = s_cfg.lat;
        *out_lon = s_cfg.lon;
        if (strcmp(s_cfg.city, "auto") != 0) snprintf(out_city, city_sz, "%s", s_cfg.city);
        else snprintf(out_city, city_sz, "%.2f,%.2f", s_cfg.lat, s_cfg.lon);
        return true;
    }

    char *buf = malloc(4096);
    if (!buf) return false;
    bool ok = false;

    if (strcmp(s_cfg.city, "auto") != 0) {
        // Explicit city name -> geocode via Open-Meteo HTTP
        char enc[96], url[192];
        url_encode_simple(s_cfg.city, enc, sizeof(enc));
        snprintf(url, sizeof(url), "http://geocoding-api.open-meteo.com/v1/search?name=%s&count=1", enc);
        if (http_get_text(url, buf, 4096) > 0) {
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *res = cJSON_GetObjectItem(root, "results");
                cJSON *it = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : NULL;
                if (it) {
                    cJSON *jlat = cJSON_GetObjectItem(it, "latitude");
                    cJSON *jlon = cJSON_GetObjectItem(it, "longitude");
                    cJSON *jn   = cJSON_GetObjectItem(it, "name");
                    if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
                        *out_lat = jlat->valuedouble;
                        *out_lon = jlon->valuedouble;
                        snprintf(out_city, city_sz, "%s",
                                 (cJSON_IsString(jn) && jn->valuestring[0]) ? jn->valuestring : s_cfg.city);
                        ok = true;
                    }
                }
                cJSON_Delete(root);
            }
        }
    } else {
        // Auto-detect city & coordinates via ip-api.com (plain HTTP, zero API key)
        if (http_get_text("http://ip-api.com/json/?fields=status,city,lat,lon,offset", buf, 4096) > 0) {
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *jlat = cJSON_GetObjectItem(root, "lat");
                cJSON *jlon = cJSON_GetObjectItem(root, "lon");
                cJSON *jc   = cJSON_GetObjectItem(root, "city");
                cJSON *joff = cJSON_GetObjectItem(root, "offset");
                if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
                    *out_lat = jlat->valuedouble;
                    *out_lon = jlon->valuedouble;
                    snprintf(out_city, city_sz, "%s",
                             (cJSON_IsString(jc) && jc->valuestring[0]) ? jc->valuestring : "Local");
                    if (cJSON_IsNumber(joff) && !s_cfg.has_tz_override) {
                        *out_tz_sec = joff->valueint;
                    }
                    ok = true;
                }
                cJSON_Delete(root);
            }
        }
    }

    free(buf);
    return ok;
}

static bool fetch_weather(double lat, double lon, const char *city, int tz_hint_sec) {
    state_set_status("Weather...", true);
    char url[320];
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=3&timezone=auto",
             lat, lon);

    char *buf = malloc(6144);
    if (!buf) return false;
    int len = http_get_text(url, buf, 6144);
    if (len <= 0) {
        free(buf);
        return false;
    }

    bool ok = false;
    cJSON *root = cJSON_Parse(buf);
    if (root) {
        cJSON *cur = cJSON_GetObjectItem(root, "current");
        cJSON *daily = cJSON_GetObjectItem(root, "daily");
        cJSON *jutc = cJSON_GetObjectItem(root, "utc_offset_seconds");

        if (cJSON_IsObject(cur)) {
            if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

            cJSON *jt  = cJSON_GetObjectItem(cur, "temperature_2m");
            cJSON *jf  = cJSON_GetObjectItem(cur, "apparent_temperature");
            cJSON *jh  = cJSON_GetObjectItem(cur, "relative_humidity_2m");
            cJSON *jw  = cJSON_GetObjectItem(cur, "weather_code");
            cJSON *jwd = cJSON_GetObjectItem(cur, "wind_speed_10m");
            cJSON *jd  = cJSON_GetObjectItem(cur, "is_day");

            if (cJSON_IsNumber(jt))  s_state.temp_c   = (float)jt->valuedouble;
            if (cJSON_IsNumber(jf))  s_state.feels_c  = (float)jf->valuedouble;
            if (cJSON_IsNumber(jh))  s_state.humidity = jh->valueint;
            if (cJSON_IsNumber(jw))  s_state.wmo      = jw->valueint;
            if (cJSON_IsNumber(jwd)) s_state.wind_kmh = (float)jwd->valuedouble;
            if (cJSON_IsNumber(jd))  s_state.is_day   = (jd->valueint != 0);

            if (!s_cfg.has_tz_override) {
                if (cJSON_IsNumber(jutc)) s_state.tz_offset_sec = jutc->valueint;
                else s_state.tz_offset_sec = tz_hint_sec;
            }
            snprintf(s_state.city, sizeof(s_state.city), "%.31s", city);

            if (cJSON_IsObject(daily)) {
                cJSON *dt = cJSON_GetObjectItem(daily, "time");
                cJSON *dw = cJSON_GetObjectItem(daily, "weather_code");
                cJSON *dx = cJSON_GetObjectItem(daily, "temperature_2m_max");
                cJSON *dn = cJSON_GetObjectItem(daily, "temperature_2m_min");
                for (int i = 0; i < 3; i++) {
                    cJSON *it_t = cJSON_IsArray(dt) ? cJSON_GetArrayItem(dt, i) : NULL;
                    cJSON *it_w = cJSON_IsArray(dw) ? cJSON_GetArrayItem(dw, i) : NULL;
                    cJSON *it_x = cJSON_IsArray(dx) ? cJSON_GetArrayItem(dx, i) : NULL;
                    cJSON *it_n = cJSON_IsArray(dn) ? cJSON_GetArrayItem(dn, i) : NULL;
                    if (cJSON_IsString(it_t)) snprintf(s_state.days[i].date, sizeof(s_state.days[i].date), "%.11s", it_t->valuestring);
                    if (cJSON_IsNumber(it_w)) s_state.days[i].wmo   = it_w->valueint;
                    if (cJSON_IsNumber(it_x)) s_state.days[i].t_max = (float)it_x->valuedouble;
                    if (cJSON_IsNumber(it_n)) s_state.days[i].t_min = (float)it_n->valuedouble;
                }
            }

            s_state.valid = true;
            time(&s_state.last_sync_epoch);
            save_wx_nvs_cache();
            ok = true;
            if (s_lock) xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "Weather OK: %s %.1fC wmo=%d hum=%d%%", city, s_state.temp_c, s_state.wmo, s_state.humidity);
        }
        cJSON_Delete(root);
    }
    free(buf);
    return ok;
}

static void run_one_sync(void) {
    state_set_status("Wi-Fi...", true);
    esp_err_t we = byok_wifi_autoconnect(10000, NULL, 0);
    if (we != ESP_OK) {
        byok_wifi_deinit();
        state_set_status("No Wi-Fi", false);
        return;
    }

    bool ntp_ok = do_sntp_sync();
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (ntp_ok) s_state.ntp_synced = true;
    if (s_lock) xSemaphoreGive(s_lock);

    double lat = 0.0, lon = 0.0;
    char city[32] = "Local";
    int tz_hint = s_state.tz_offset_sec;
    bool wx_ok = false;

    state_set_status("Locate...", true);
    if (resolve_location(&lat, &lon, city, sizeof(city), &tz_hint)) {
        wx_ok = fetch_weather(lat, lon, city, tz_hint);
    }

    // Power down Wi-Fi immediately after sync to maximize desk battery life!
    byok_wifi_deinit();

    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.syncing = false;
    s_state.wifi_online = false;
    if (wx_ok && ntp_ok) snprintf(s_state.status, sizeof(s_state.status), "OK");
    else if (ntp_ok)     snprintf(s_state.status, sizeof(s_state.status), "NTP OK");
    else if (wx_ok)      snprintf(s_state.status, sizeof(s_state.status), "WX OK");
    else                 snprintf(s_state.status, sizeof(s_state.status), "Sync Err");
    s_state.next_sync_us = esp_timer_get_time() + (int64_t)s_cfg.sync_interval_min * 60LL * 1000000LL;
    if (s_lock) xSemaphoreGive(s_lock);
}

static void sync_worker_task(void *arg) {
    (void)arg;
    // Initial sync right after startup
    run_one_sync();

    while (!s_stop) {
        if (s_manual_req) {
            s_manual_req = false;
            run_one_sync();
            continue;
        }
        int64_t now = esp_timer_get_time();
        int64_t next = 0;
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
        next = s_state.next_sync_us;
        if (s_lock) xSemaphoreGive(s_lock);

        if (next > 0 && now >= next) {
            run_one_sync();
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

void weather_net_start(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    memset(&s_state, 0, sizeof(s_state));
    s_state.wmo = -1;
    s_state.is_day = true;
    snprintf(s_state.city, sizeof(s_state.city), "---");
    snprintf(s_state.status, sizeof(s_state.status), "Init...");

    load_config();
    load_wx_nvs_cache();

    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_cfg.has_tz_override || !s_state.valid) {
        s_state.tz_offset_sec = s_cfg.tz_offset_sec;
    }
    s_state.sync_interval_min = s_cfg.sync_interval_min;
    s_state.use_fahrenheit = s_cfg.use_fahrenheit;
    if (s_lock) xSemaphoreGive(s_lock);

    s_stop = false;
    s_manual_req = false;
    xTaskCreatePinnedToCore(sync_worker_task, "wx_sync", 8192, NULL, 4, &s_task, 0);
}

void weather_net_stop(void) {
    s_stop = true;
    for (int i = 0; i < 20 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    byok_wifi_deinit();
}

void weather_net_trigger_sync(void) {
    s_manual_req = true;
}
