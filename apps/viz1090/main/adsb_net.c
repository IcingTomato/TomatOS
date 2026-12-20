#include "adsb_net.h"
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

static const char *TAG = "adsb_net";

#define HTTP_BUF_MAX    (192 * 1024)
#define TRAIL_SLOTS     96

static const adsb_sector_preset_t s_presets[ADSB_SECTOR_COUNT] = {
    {"AUTO", "Local (IP)",     31.1443,  121.8083},
    {"PVG",  "SH Pudong",      31.1443,  121.8083},
    {"SHA",  "SH Hongqiao",    31.1979,  121.3363},
    {"PEK",  "Beijing Cap",    40.0799,  116.6031},
    {"HKG",  "Hong Kong",      22.3080,  113.9185},
    {"TPE",  "Taipei Taoyuan", 25.0797,  121.2342},
    {"HND",  "Tokyo Haneda",   35.5494,  139.7798},
    {"SIN",  "Singapore",       1.3644,  103.9915},
    {"LHR",  "London LHR",     51.4700,   -0.4543},
    {"SFO",  "San Francisco",  37.6213, -122.3790},
    {"JFK",  "New York JFK",   40.6413,  -73.7781},
};

typedef struct {
    char   sector_name[16];
    double custom_lat;
    double custom_lon;
    bool   has_custom_coords;
    int    range_nm;
    int    poll_sec;
    char   source_url[128];
} viz_cfg_t;

typedef struct {
    char            hex[8];
    adsb_trail_pt_t pts[ADSB_TRAIL_LEN];
    int             len;
    int64_t         last_ms;
} trail_slot_t;

typedef struct {
    char   *buf;
    size_t  cap;
    size_t  len;
} http_acc_t;

static viz_cfg_t         s_cfg;
static adsb_snapshot_t   s_snap;
static trail_slot_t      s_trails[TRAIL_SLOTS];
static double            s_auto_lat = 35.5494;
static double            s_auto_lon = 139.7798;
static char              s_auto_city[12] = "AUTO";
static bool              s_auto_resolved = false;

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t      s_task = NULL;
static volatile bool     s_stop = false;
static volatile bool     s_wake = false;
static volatile int      s_req_sector = 0;
static volatile int      s_req_range = 60;
static volatile bool     s_sector_changed = false;

const adsb_sector_preset_t *adsb_get_preset(int idx) {
    if (idx < 0 || idx >= ADSB_SECTOR_COUNT) return &s_presets[0];
    return &s_presets[idx];
}

bool adsb_has_lan_source(void) {
    return s_cfg.source_url[0] != '\0';
}

static void write_default_config_if_missing(void) {
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(VIZ1090_CONFIG_PATH, "rb");
    if (f) {
        fclose(f);
        return;
    }
    byok_sd_ensure_dirs();
    f = fopen(VIZ1090_CONFIG_PATH, "wb");
    if (!f) return;
    static const char *DEF_JSON =
        "{\n"
        "  \"sector\": \"auto\",\n"
        "  \"lat\": 0,\n"
        "  \"lon\": 0,\n"
        "  \"range_nm\": 60,\n"
        "  \"poll_sec\": 6,\n"
        "  \"source_url\": \"\"\n"
        "}\n";
    fwrite(DEF_JSON, 1, strlen(DEF_JSON), f);
    fclose(f);
}

static int find_preset_by_code(const char *s) {
    if (!s || !s[0]) return -2;
    for (int i = 0; i < ADSB_SECTOR_COUNT; i++) {
        if (strcasecmp(s, s_presets[i].code) == 0) return i;
    }
    if (strcasecmp(s, "lan") == 0 || strcasecmp(s, "local") == 0) return -1;
    return -2;
}

static void load_config(void) {
    memset(&s_cfg, 0, sizeof(s_cfg));
    snprintf(s_cfg.sector_name, sizeof(s_cfg.sector_name), "auto");
    s_cfg.range_nm = 60;
    s_cfg.poll_sec = 6;

    write_default_config_if_missing();
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(VIZ1090_CONFIG_PATH, "rb");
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
                cJSON *jsec = cJSON_GetObjectItem(root, "sector");
                cJSON *jlat = cJSON_GetObjectItem(root, "lat");
                cJSON *jlon = cJSON_GetObjectItem(root, "lon");
                cJSON *jrng = cJSON_GetObjectItem(root, "range_nm");
                cJSON *jpoll = cJSON_GetObjectItem(root, "poll_sec");
                cJSON *jurl = cJSON_GetObjectItem(root, "source_url");
                if (cJSON_IsString(jsec) && jsec->valuestring[0]) {
                    snprintf(s_cfg.sector_name, sizeof(s_cfg.sector_name), "%.15s", jsec->valuestring);
                }
                if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon) &&
                    (fabs(jlat->valuedouble) > 0.001 || fabs(jlon->valuedouble) > 0.001)) {
                    s_cfg.custom_lat = jlat->valuedouble;
                    s_cfg.custom_lon = jlon->valuedouble;
                    s_cfg.has_custom_coords = true;
                }
                if (cJSON_IsNumber(jrng) && jrng->valueint >= 10 && jrng->valueint <= 250) {
                    s_cfg.range_nm = jrng->valueint;
                }
                if (cJSON_IsNumber(jpoll) && jpoll->valueint >= 2 && jpoll->valueint <= 60) {
                    s_cfg.poll_sec = jpoll->valueint;
                }
                if (cJSON_IsString(jurl) && jurl->valuestring[0]) {
                    snprintf(s_cfg.source_url, sizeof(s_cfg.source_url), "%.127s", jurl->valuestring);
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
    esp_http_client_set_header(cli, "Accept", "application/json");
    esp_http_client_set_header(cli, "Accept-Encoding", "identity");

    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);

    if (out_len) *out_len = acc.len;
    if (err != ESP_OK || status != 200 || acc.len == 0) {
        ESP_LOGW(TAG, "GET %s failed: err=%d http=%d len=%u", url, (int)err, status, (unsigned)acc.len);
        return false;
    }
    return true;
}

static void resolve_auto_location(char *scratch, size_t cap) {
    if (s_cfg.has_custom_coords) {
        s_auto_lat = s_cfg.custom_lat;
        s_auto_lon = s_cfg.custom_lon;
        snprintf(s_auto_city, sizeof(s_auto_city), "HOME");
        s_auto_resolved = true;
        return;
    }
    if (s_auto_resolved) return;

    size_t len = 0;
    if (http_get_to_buf("http://ip-api.com/json/?fields=status,city,lat,lon", scratch, cap, &len, 6000)) {
        cJSON *root = cJSON_Parse(scratch);
        if (root) {
            cJSON *st = cJSON_GetObjectItem(root, "status");
            cJSON *la = cJSON_GetObjectItem(root, "lat");
            cJSON *lo = cJSON_GetObjectItem(root, "lon");
            cJSON *ci = cJSON_GetObjectItem(root, "city");
            if (cJSON_IsString(st) && strcmp(st->valuestring, "success") == 0 &&
                cJSON_IsNumber(la) && cJSON_IsNumber(lo)) {
                s_auto_lat = la->valuedouble;
                s_auto_lon = lo->valuedouble;
                if (cJSON_IsString(ci) && ci->valuestring[0]) {
                    // Build short 3-6 char uppercase sector tag from city name
                    int j = 0;
                    for (int i = 0; ci->valuestring[i] && j < 6; i++) {
                        unsigned char ch = (unsigned char)ci->valuestring[i];
                        if (isalnum(ch)) s_auto_city[j++] = (char)toupper(ch);
                    }
                    s_auto_city[j] = '\0';
                }
                if (!s_auto_city[0]) snprintf(s_auto_city, sizeof(s_auto_city), "LOCAL");
                s_auto_resolved = true;
                ESP_LOGI(TAG, "Auto-geo: %s (%.4f, %.4f)", s_auto_city, s_auto_lat, s_auto_lon);
            }
            cJSON_Delete(root);
        }
    }
}

// ---------- Zero-allocation lightweight JSON scanner for readsb/adsb.fi/adsb.lol ----------

static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

// Parse JSON string starting at opening '"', writes unescaped text to out, returns pointer after closing '"'
static const char *parse_json_str(const char *p, const char *end, char *out, size_t out_sz) {
    if (p >= end || *p != '"') return p;
    p++;
    size_t n = 0;
    while (p < end) {
        char c = *p++;
        if (c == '"') break;
        if (c == '\\' && p < end) {
            c = *p++;
        }
        if (out && n + 1 < out_sz) out[n++] = c;
    }
    if (out && out_sz > 0) out[n] = '\0';
    return p;
}

// Skip any single JSON value (string, number, object, array, true/false/null)
static const char *skip_json_val(const char *p, const char *end) {
    p = skip_ws(p, end);
    if (p >= end) return p;
    if (*p == '"') {
        return parse_json_str(p, end, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < end) {
            if (*p == '"') {
                p = parse_json_str(p, end, NULL, 0);
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                p++;
                if (depth <= 0) break;
                continue;
            }
            p++;
        }
        return p;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return p;
}

static void trim_spaces(char *s) {
    int n = (int)strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    int lead = 0;
    while (s[lead] && isspace((unsigned char)s[lead])) lead++;
    if (lead > 0) memmove(s, s + lead, strlen(s + lead) + 1);
}

static bool parse_one_aircraft(const char *obj_start, const char *obj_end,
                               double lat0, double lon0, double cos_lat0,
                               adsb_aircraft_t *out) {
    memset(out, 0, sizeof(*out));
    out->alt_ft = -1;

    bool has_lat = false, has_lon = false;
    bool has_alt_baro = false;
    int32_t alt_geom = -1;
    bool has_baro_rate = false;
    int32_t geom_rate = 0;
    bool has_true_hdg = false;
    float true_hdg = 0.0f;

    const char *p = skip_ws(obj_start, obj_end);
    if (p >= obj_end || *p != '{') return false;
    p++;

    while (p < obj_end) {
        p = skip_ws(p, obj_end);
        if (p >= obj_end || *p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') { p++; continue; }

        char key[24];
        p = parse_json_str(p, obj_end, key, sizeof(key));
        p = skip_ws(p, obj_end);
        if (p >= obj_end || *p != ':') break;
        p = skip_ws(p + 1, obj_end);
        if (p >= obj_end) break;

        if (strcmp(key, "hex") == 0 && *p == '"') {
            p = parse_json_str(p, obj_end, out->hex, sizeof(out->hex));
        } else if (strcmp(key, "flight") == 0 && *p == '"') {
            char tmp[16];
            p = parse_json_str(p, obj_end, tmp, sizeof(tmp));
            trim_spaces(tmp);
            snprintf(out->callsign, sizeof(out->callsign), "%.9s", tmp);
        } else if (strcmp(key, "r") == 0 && *p == '"') {
            p = parse_json_str(p, obj_end, out->reg, sizeof(out->reg));
            trim_spaces(out->reg);
        } else if (strcmp(key, "t") == 0 && *p == '"') {
            p = parse_json_str(p, obj_end, out->type_code, sizeof(out->type_code));
            trim_spaces(out->type_code);
        } else if (strcmp(key, "squawk") == 0 && *p == '"') {
            p = parse_json_str(p, obj_end, out->squawk, sizeof(out->squawk));
            if (strcmp(out->squawk, "7500") == 0 ||
                strcmp(out->squawk, "7600") == 0 ||
                strcmp(out->squawk, "7700") == 0) {
                out->is_emergency = true;
            }
        } else if (strcmp(key, "emergency") == 0 && *p == '"') {
            char em[16];
            p = parse_json_str(p, obj_end, em, sizeof(em));
            if (em[0] && strcmp(em, "none") != 0) out->is_emergency = true;
        } else if (strcmp(key, "lat") == 0) {
            char *ep = NULL;
            out->lat = strtod(p, &ep);
            if (ep > p) { has_lat = true; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "lon") == 0) {
            char *ep = NULL;
            out->lon = strtod(p, &ep);
            if (ep > p) { has_lon = true; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "alt_baro") == 0) {
            if (*p == '"') {
                char as[12];
                p = parse_json_str(p, obj_end, as, sizeof(as));
                if (strcmp(as, "ground") == 0) {
                    out->on_ground = true;
                    out->alt_ft = 0;
                    has_alt_baro = true;
                }
            } else {
                char *ep = NULL;
                double v = strtod(p, &ep);
                if (ep > p) { out->alt_ft = (int32_t)lround(v); has_alt_baro = true; p = ep; }
                else p = skip_json_val(p, obj_end);
            }
        } else if (strcmp(key, "alt_geom") == 0) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { alt_geom = (int32_t)lround(v); p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "gs") == 0) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { out->gs_kt = (float)v; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "track") == 0) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { out->track_deg = (float)v; out->has_track = true; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "true_heading") == 0) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { true_hdg = (float)v; has_true_hdg = true; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "baro_rate") == 0) {
            char *ep = NULL;
            long v = strtol(p, &ep, 10);
            if (ep > p) { out->vrate_fpm = (int32_t)v; has_baro_rate = true; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "geom_rate") == 0) {
            char *ep = NULL;
            long v = strtol(p, &ep, 10);
            if (ep > p) { geom_rate = (int32_t)v; p = ep; }
            else p = skip_json_val(p, obj_end);
        } else if (strcmp(key, "dbFlags") == 0) {
            char *ep = NULL;
            long v = strtol(p, &ep, 10);
            if (ep > p) {
                if (v & 1) out->is_military = true;
                p = ep;
            } else {
                p = skip_json_val(p, obj_end);
            }
        } else {
            p = skip_json_val(p, obj_end);
        }
    }

    if (!has_lat || !has_lon) return false;
    if (!has_alt_baro && alt_geom >= 0) out->alt_ft = alt_geom;
    if (!has_baro_rate) out->vrate_fpm = geom_rate;
    if (!out->has_track && has_true_hdg) {
        out->track_deg = true_hdg;
        out->has_track = true;
    }
    if (!out->callsign[0]) {
        if (out->reg[0]) snprintf(out->callsign, sizeof(out->callsign), "%.9s", out->reg);
        else if (out->hex[0]) snprintf(out->callsign, sizeof(out->callsign), "%.7s", out->hex);
        else snprintf(out->callsign, sizeof(out->callsign), "UNKNOWN");
    }

    double dy = (out->lat - lat0) * 60.0;
    double dx = (out->lon - lon0) * 60.0 * cos_lat0;
    out->dist_nm = (float)hypot(dx, dy);
    float brg = (float)(atan2(dx, dy) * (180.0 / M_PI));
    if (brg < 0.0f) brg += 360.0f;
    out->brg_deg = brg;
    return true;
}

static int cmp_ac_dist(const void *a, const void *b) {
    const adsb_aircraft_t *aa = (const adsb_aircraft_t *)a;
    const adsb_aircraft_t *bb = (const adsb_aircraft_t *)b;
    if (aa->dist_nm < bb->dist_nm) return -1;
    if (aa->dist_nm > bb->dist_nm) return 1;
    return 0;
}

static void update_trail_for_ac(adsb_aircraft_t *a, int64_t now_ms, double cos_lat0) {
    if (!a->hex[0]) return;
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < TRAIL_SLOTS; i++) {
        if (s_trails[i].hex[0] && strcmp(s_trails[i].hex, a->hex) == 0) {
            slot = i;
            break;
        }
        if (!s_trails[i].hex[0] && slot < 0) slot = i;
        if (s_trails[i].last_ms < s_trails[oldest].last_ms) oldest = i;
    }
    if (slot < 0) slot = oldest;

    trail_slot_t *t = &s_trails[slot];
    if (strcmp(t->hex, a->hex) != 0) {
        memset(t, 0, sizeof(*t));
        snprintf(t->hex, sizeof(t->hex), "%.7s", a->hex);
    }
    t->last_ms = now_ms;

    bool append = (t->len == 0);
    if (!append) {
        adsb_trail_pt_t last = t->pts[t->len - 1];
        double dy = (a->lat - (double)last.lat) * 60.0;
        double dx = (a->lon - (double)last.lon) * 60.0 * cos_lat0;
        if (hypot(dx, dy) >= 0.06) append = true;
    }
    if (append) {
        if (t->len < ADSB_TRAIL_LEN) {
            t->pts[t->len].lat = (float)a->lat;
            t->pts[t->len].lon = (float)a->lon;
            t->len++;
        } else {
            memmove(&t->pts[0], &t->pts[1], sizeof(adsb_trail_pt_t) * (ADSB_TRAIL_LEN - 1));
            t->pts[ADSB_TRAIL_LEN - 1].lat = (float)a->lat;
            t->pts[ADSB_TRAIL_LEN - 1].lon = (float)a->lon;
        }
    }

    a->trail_len = t->len;
    memcpy(a->trail, t->pts, sizeof(adsb_trail_pt_t) * (size_t)t->len);
}

// Zero-allocation parser for Flightradar24 feed.js JSON:
// { "full_count":..., "43100f89": [hex, lat, lon, hdg, alt, gs, sqk, radar, type, reg, ts, orig, dest, flt, gnd, vspd, callsign, ...], ... }
static bool parse_fr24_array(const char *arr_start, const char *arr_end,
                             double lat0, double lon0, double cos_lat0,
                             adsb_aircraft_t *out) {
    memset(out, 0, sizeof(*out));
    out->alt_ft = -1;

    const char *p = skip_ws(arr_start, arr_end);
    if (p >= arr_end || *p != '[') return false;
    p++;

    bool has_lat = false, has_lon = false;
    char flt_num[12] = "";
    char call_s[12] = "";
    int field = 0;

    while (p < arr_end) {
        p = skip_ws(p, arr_end);
        if (p >= arr_end || *p == ']') break;
        if (*p == ',') { p++; continue; }

        if (field == 0 && *p == '"') {
            p = parse_json_str(p, arr_end, out->hex, sizeof(out->hex));
        } else if (field == 1) {
            char *ep = NULL;
            out->lat = strtod(p, &ep);
            if (ep > p) { has_lat = true; p = ep; } else p = skip_json_val(p, arr_end);
        } else if (field == 2) {
            char *ep = NULL;
            out->lon = strtod(p, &ep);
            if (ep > p) { has_lon = true; p = ep; } else p = skip_json_val(p, arr_end);
        } else if (field == 3) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { out->track_deg = (float)v; out->has_track = true; p = ep; }
            else p = skip_json_val(p, arr_end);
        } else if (field == 4) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { out->alt_ft = (int32_t)lround(v); p = ep; }
            else p = skip_json_val(p, arr_end);
        } else if (field == 5) {
            char *ep = NULL;
            double v = strtod(p, &ep);
            if (ep > p) { out->gs_kt = (float)v; p = ep; }
            else p = skip_json_val(p, arr_end);
        } else if (field == 6 && *p == '"') {
            p = parse_json_str(p, arr_end, out->squawk, sizeof(out->squawk));
            if (strcmp(out->squawk, "7500") == 0 ||
                strcmp(out->squawk, "7600") == 0 ||
                strcmp(out->squawk, "7700") == 0) {
                out->is_emergency = true;
            }
        } else if (field == 8 && *p == '"') {
            p = parse_json_str(p, arr_end, out->type_code, sizeof(out->type_code));
            trim_spaces(out->type_code);
        } else if (field == 9 && *p == '"') {
            p = parse_json_str(p, arr_end, out->reg, sizeof(out->reg));
            trim_spaces(out->reg);
        } else if (field == 11 && *p == '"') {
            p = parse_json_str(p, arr_end, out->orig, sizeof(out->orig));
            trim_spaces(out->orig);
        } else if (field == 12 && *p == '"') {
            p = parse_json_str(p, arr_end, out->dest, sizeof(out->dest));
            trim_spaces(out->dest);
        } else if (field == 13 && *p == '"') {
            p = parse_json_str(p, arr_end, flt_num, sizeof(flt_num));
            trim_spaces(flt_num);
        } else if (field == 14) {
            char *ep = NULL;
            long v = strtol(p, &ep, 10);
            if (ep > p) { out->on_ground = (v != 0); p = ep; }
            else p = skip_json_val(p, arr_end);
        } else if (field == 15) {
            char *ep = NULL;
            long v = strtol(p, &ep, 10);
            if (ep > p) { out->vrate_fpm = (int32_t)v; p = ep; }
            else p = skip_json_val(p, arr_end);
        } else if (field == 16 && *p == '"') {
            p = parse_json_str(p, arr_end, call_s, sizeof(call_s));
            trim_spaces(call_s);
        } else {
            p = skip_json_val(p, arr_end);
        }
        field++;
    }

    if (!has_lat || !has_lon || field < 14) return false;
    if (out->on_ground) out->alt_ft = 0;

    if (call_s[0]) snprintf(out->callsign, sizeof(out->callsign), "%.9s", call_s);
    else if (flt_num[0]) snprintf(out->callsign, sizeof(out->callsign), "%.9s", flt_num);
    else if (out->reg[0]) snprintf(out->callsign, sizeof(out->callsign), "%.9s", out->reg);
    else if (out->hex[0]) snprintf(out->callsign, sizeof(out->callsign), "%.7s", out->hex);
    else snprintf(out->callsign, sizeof(out->callsign), "UNKNOWN");

    double dy = (out->lat - lat0) * 60.0;
    double dx = (out->lon - lon0) * 60.0 * cos_lat0;
    out->dist_nm = (float)hypot(dx, dy);
    float brg = (float)(atan2(dx, dy) * (180.0 / M_PI));
    if (brg < 0.0f) brg += 360.0f;
    out->brg_deg = brg;
    return true;
}

static bool parse_fr24_payload(const char *json, size_t len,
                               double lat0, double lon0,
                               adsb_aircraft_t *dst, int max_dst,
                               int *out_count, int *out_total) {
    const char *end = json + len;
    const char *p = skip_ws(json, end);
    if (p >= end || *p != '{') return false;
    p++;

    double cos_lat0 = cos(lat0 * (M_PI / 180.0));
    if (cos_lat0 < 0.1) cos_lat0 = 0.1;

    int tmp_cap = 256;
    adsb_aircraft_t *tmp = heap_caps_calloc((size_t)tmp_cap, sizeof(adsb_aircraft_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp_cap = max_dst;
        tmp = calloc((size_t)tmp_cap, sizeof(adsb_aircraft_t));
    }
    if (!tmp) return false;

    int found = 0;
    int total_seen = 0;
    while (p < end) {
        p = skip_ws(p, end);
        if (p >= end || *p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') { p++; continue; }

        char key[24];
        p = parse_json_str(p, end, key, sizeof(key));
        p = skip_ws(p, end);
        if (p >= end || *p != ':') break;
        p = skip_ws(p + 1, end);
        if (p >= end) break;

        if (*p == '[') {
            const char *arr_start = p;
            const char *arr_end = skip_json_val(p, end);
            total_seen++;
            adsb_aircraft_t ac;
            if (parse_fr24_array(arr_start, arr_end, lat0, lon0, cos_lat0, &ac)) {
                if (found < tmp_cap) tmp[found++] = ac;
            }
            p = arr_end;
        } else {
            p = skip_json_val(p, end);
        }
    }

    if (found > 1) qsort(tmp, (size_t)found, sizeof(adsb_aircraft_t), cmp_ac_dist);

    int take = (found < max_dst) ? found : max_dst;
    int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < take; i++) {
        dst[i] = tmp[i];
        update_trail_for_ac(&dst[i], now_ms, cos_lat0);
    }

    free(tmp);
    if (out_count) *out_count = take;
    if (out_total) *out_total = total_seen;
    return true;
}

static bool parse_adsb_payload(const char *json, size_t len,
                               double lat0, double lon0,
                               adsb_aircraft_t *dst, int max_dst,
                               int *out_count, int *out_total) {
    const char *end = json + len;
    const char *arr = NULL;

    // Find "aircraft":[ or "ac":[
    const char *k1 = strstr(json, "\"aircraft\"");
    const char *k2 = strstr(json, "\"ac\"");
    const char *k = (k1 && (!k2 || k1 < k2)) ? k1 : k2;
    if (!k) return false;
    const char *p = strchr(k, '[');
    if (!p || p >= end) return false;
    arr = p + 1;

    double cos_lat0 = cos(lat0 * (M_PI / 180.0));
    if (cos_lat0 < 0.1) cos_lat0 = 0.1;

    // Temporary pool in PSRAM so we can sort ALL parsed aircraft by distance before taking closest 48
    int tmp_cap = 256;
    adsb_aircraft_t *tmp = heap_caps_calloc((size_t)tmp_cap, sizeof(adsb_aircraft_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) {
        tmp_cap = max_dst;
        tmp = calloc((size_t)tmp_cap, sizeof(adsb_aircraft_t));
    }
    if (!tmp) return false;

    int found = 0;
    int total_seen = 0;
    p = arr;
    while (p < end) {
        p = skip_ws(p, end);
        if (p >= end || *p == ']') break;
        if (*p == ',') { p++; continue; }
        if (*p != '{') { p++; continue; }

        const char *obj_start = p;
        const char *obj_end = skip_json_val(p, end);
        total_seen++;

        adsb_aircraft_t ac;
        if (parse_one_aircraft(obj_start, obj_end, lat0, lon0, cos_lat0, &ac)) {
            if (found < tmp_cap) {
                tmp[found++] = ac;
            }
        }
        p = obj_end;
    }

    if (found > 1) qsort(tmp, (size_t)found, sizeof(adsb_aircraft_t), cmp_ac_dist);

    int take = (found < max_dst) ? found : max_dst;
    int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < take; i++) {
        dst[i] = tmp[i];
        update_trail_for_ac(&dst[i], now_ms, cos_lat0);
    }

    free(tmp);
    if (out_count) *out_count = take;
    if (out_total) *out_total = total_seen;
    return true;
}

static void get_sector_center(int sec, double *lat, double *lon, char *code, size_t code_sz) {
    if (sec == -1 && s_cfg.source_url[0]) {
        *lat = s_cfg.has_custom_coords ? s_cfg.custom_lat : s_auto_lat;
        *lon = s_cfg.has_custom_coords ? s_cfg.custom_lon : s_auto_lon;
        snprintf(code, code_sz, "LAN");
    } else if (sec <= 0) {
        *lat = s_auto_lat;
        *lon = s_auto_lon;
        snprintf(code, code_sz, "%s", s_auto_city[0] ? s_auto_city : "AUTO");
    } else {
        if (sec >= ADSB_SECTOR_COUNT) sec = 1;
        *lat = s_presets[sec].lat;
        *lon = s_presets[sec].lon;
        snprintf(code, code_sz, "%s", s_presets[sec].code);
    }
}

static void set_status(const char *msg, bool fetching) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.fetching = fetching;
    s_snap.wifi_online = byok_wifi_is_connected();
    if (msg) snprintf(s_snap.status, sizeof(s_snap.status), "%s", msg);
    if (s_lock) xSemaphoreGive(s_lock);
}

static void adsb_worker_task(void *arg) {
    (void)arg;
    char *http_buf = heap_caps_malloc(HTTP_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!http_buf) {
        ESP_LOGE(TAG, "PSRAM alloc failed");
        set_status("No PSRAM", false);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    set_status("Wi-Fi...", true);
    if (byok_wifi_init() == ESP_OK) {
        char ssid[33] = {0};
        if (byok_wifi_autoconnect(14000, ssid, sizeof(ssid)) == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi online: %s", ssid);
        } else {
            set_status("No Wi-Fi", false);
        }
    }

    while (!s_stop) {
        if (!byok_wifi_is_connected()) {
            set_status("Reconnecting...", true);
            char ssid[33] = {0};
            byok_wifi_autoconnect(10000, ssid, sizeof(ssid));
            if (!byok_wifi_is_connected()) {
                set_status("Wi-Fi Offline", false);
                for (int w = 0; w < 50 && !s_stop && !s_wake; w++) vTaskDelay(pdMS_TO_TICKS(100));
                s_wake = false;
                continue;
            }
        }

        if (s_sector_changed) {
            s_sector_changed = false;
            memset(s_trails, 0, sizeof(s_trails));
            if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
            s_snap.count = 0;
            s_snap.total_raw = 0;
            s_snap.seq++;
            if (s_lock) xSemaphoreGive(s_lock);
        }

        int sec = s_req_sector;
        int rng = s_req_range;
        if (sec == 0 && !s_auto_resolved) {
            set_status("Geo IP...", true);
            resolve_auto_location(http_buf, 8192);
        }

        double lat0 = 0, lon0 = 0;
        char code[12] = {0};
        get_sector_center(sec, &lat0, &lon0, code, sizeof(code));

        // Update sector header immediately while fetching
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
        s_snap.center_lat = lat0;
        s_snap.center_lon = lon0;
        s_snap.range_nm = rng;
        s_snap.sector_idx = sec;
        snprintf(s_snap.sector_code, sizeof(s_snap.sector_code), "%s", code);
        s_snap.fetching = true;
        s_snap.wifi_online = true;
        if (s_snap.count == 0) snprintf(s_snap.status, sizeof(s_snap.status), "Scanning %s...", code);
        if (s_lock) xSemaphoreGive(s_lock);

        // Request slightly wider radius (1.5x) so wide-screen edges of the 240x80 scope stay populated
        int api_dist = (rng * 3) / 2;
        if (api_dist > 250) api_dist = 250;
        if (api_dist < 25) api_dist = 25;

        char url[256];
        size_t rx_len = 0;
        bool ok = false;
        bool is_fr24 = false;
        const char *src_name = "fr24";

        if (sec == -1 && s_cfg.source_url[0]) {
            src_name = "dump1090";
            ok = http_get_to_buf(s_cfg.source_url, http_buf, HTTP_BUF_MAX, &rx_len, 5000);
        } else {
            // Primary: Flightradar24 public bounding-box feed (full global + China PVG/SHA/PEK coverage + routes!)
            double cos_l = cos(lat0 * (M_PI / 180.0));
            if (cos_l < 0.15) cos_l = 0.15;
            double dlat = (double)api_dist / 60.0;
            double dlon = (double)api_dist / (60.0 * cos_l);
            snprintf(url, sizeof(url),
                     "https://data-cloud.flightradar24.com/zones/fcgi/feed.js"
                     "?bounds=%.3f,%.3f,%.3f,%.3f"
                     "&faa=1&satellite=1&mlat=1&flarm=1&adsb=1&gnd=1&air=1&vehicles=0&estimated=1&maxage=14400&gliders=0&stats=0",
                     lat0 + dlat, lat0 - dlat, lon0 - dlon, lon0 + dlon);
            ok = http_get_to_buf(url, http_buf, HTTP_BUF_MAX, &rx_len, 9000);
            if (ok) {
                is_fr24 = true;
                src_name = "fr24";
            } else if (!s_stop) {
                // Fallback 1: opendata.adsb.fi
                src_name = "adsb.fi";
                snprintf(url, sizeof(url),
                         "https://opendata.adsb.fi/api/v2/lat/%.4f/lon/%.4f/dist/%d",
                         lat0, lon0, api_dist);
                ok = http_get_to_buf(url, http_buf, HTTP_BUF_MAX, &rx_len, 9000);
            }
            if (!ok && !s_stop) {
                // Fallback 2: api.adsb.lol
                src_name = "adsb.lol";
                snprintf(url, sizeof(url),
                         "https://api.adsb.lol/v2/point/%.4f/%.4f/%d",
                         lat0, lon0, api_dist);
                ok = http_get_to_buf(url, http_buf, HTTP_BUF_MAX, &rx_len, 9000);
            }
        }

        if (s_stop) break;

        if (ok) {
            adsb_aircraft_t *parsed = calloc(ADSB_MAX_AC, sizeof(adsb_aircraft_t));
            int cnt = 0, tot = 0;
            bool p_ok = false;
            if (parsed) {
                if (is_fr24) {
                    p_ok = parse_fr24_payload(http_buf, rx_len, lat0, lon0, parsed, ADSB_MAX_AC, &cnt, &tot);
                } else {
                    p_ok = parse_adsb_payload(http_buf, rx_len, lat0, lon0, parsed, ADSB_MAX_AC, &cnt, &tot);
                }
            }
            if (p_ok) {
                if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
                memcpy(s_snap.ac, parsed, sizeof(adsb_aircraft_t) * (size_t)cnt);
                s_snap.count = cnt;
                s_snap.total_raw = tot;
                s_snap.has_fix = true;
                s_snap.fetching = false;
                s_snap.last_ok_ms = esp_timer_get_time() / 1000LL;
                snprintf(s_snap.source_name, sizeof(s_snap.source_name), "%s", src_name);
                snprintf(s_snap.status, sizeof(s_snap.status), "LIVE");
                s_snap.seq++;
                if (s_lock) xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "[%s] %s (%dNM): %d/%d AC (%u B)",
                         src_name, code, rng, cnt, tot, (unsigned)rx_len);
            } else {
                set_status("Parse Err", false);
            }
            free(parsed);
        } else {
            set_status("Feed Timeout", false);
        }

        int wait_ticks = (sec == -1) ? 20 : (s_cfg.poll_sec * 10);
        if (wait_ticks < 20) wait_ticks = 20;
        s_wake = false;
        for (int w = 0; w < wait_ticks && !s_stop && !s_wake; w++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        s_wake = false;
    }

    free(http_buf);
    s_task = NULL;
    vTaskDelete(NULL);
}

void adsb_net_start(int init_sector, int init_range_nm) {
    memset(&s_snap, 0, sizeof(s_snap));
    memset(s_trails, 0, sizeof(s_trails));
    load_config();

    if (init_sector >= -1 && init_sector < ADSB_SECTOR_COUNT) {
        if (init_sector == -1 && !s_cfg.source_url[0]) init_sector = 0;
        s_req_sector = init_sector;
    } else if (s_cfg.source_url[0]) {
        s_req_sector = -1;
    } else {
        int p = find_preset_by_code(s_cfg.sector_name);
        s_req_sector = (p >= 0) ? p : 0;
    }

    s_req_range = (init_range_nm >= 10 && init_range_nm <= 250) ? init_range_nm : s_cfg.range_nm;
    s_snap.range_nm = s_req_range;
    s_snap.sector_idx = s_req_sector;
    snprintf(s_snap.sector_code, sizeof(s_snap.sector_code), "%s",
             (s_req_sector == -1) ? "LAN" : adsb_get_preset(s_req_sector)->code);
    snprintf(s_snap.status, sizeof(s_snap.status), "Starting...");

    s_lock = xSemaphoreCreateMutex();
    s_stop = false;
    s_wake = false;
    xTaskCreatePinnedToCore(adsb_worker_task, "adsb_net", 8192, NULL, 4, &s_task, 0);
}

void adsb_net_stop(void) {
    s_stop = true;
    s_wake = true;
    for (int i = 0; i < 40 && s_task != NULL; i++) vTaskDelay(pdMS_TO_TICKS(50));
    byok_wifi_deinit();
}

void adsb_net_get_snapshot(adsb_snapshot_t *out) {
    if (!out) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_snap;
    out->wifi_online = byok_wifi_is_connected();
    if (s_lock) xSemaphoreGive(s_lock);
}

void adsb_net_set_sector(int sector_idx) {
    if (sector_idx == -1 && !s_cfg.source_url[0]) sector_idx = 0;
    if (sector_idx < -1 || sector_idx >= ADSB_SECTOR_COUNT) sector_idx = 0;
    s_req_sector = sector_idx;
    s_sector_changed = true;
    s_wake = true;
}

void adsb_net_set_range(int range_nm) {
    if (range_nm < 10) range_nm = 10;
    if (range_nm > 250) range_nm = 250;
    s_req_range = range_nm;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.range_nm = range_nm;
    if (s_lock) xSemaphoreGive(s_lock);
    s_wake = true;
}

void adsb_net_trigger_refresh(void) {
    s_wake = true;
}
