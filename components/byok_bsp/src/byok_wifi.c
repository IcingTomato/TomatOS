#include "byok_bsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs.h"

static const char *TAG = "byok_wifi";

#define WIFI_NVS_NS "byok_wifi"
#define BIT_GOT_IP  BIT0
#define BIT_FAILED  BIT1

static bool s_inited = false;
static bool s_connected = false;
static esp_netif_t *s_netif = NULL;
static EventGroupHandle_t s_evg = NULL;
static char s_ip_str[20] = "";
static char s_ssid_str[33] = "";
static int s_retries = 0;

static void wifi_evt_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_connected = false;
            s_ip_str[0] = 0;
            if (s_retries < 2) {
                s_retries++;
                esp_wifi_connect();
            } else if (s_evg) {
                xEventGroupSetBits(s_evg, BIT_FAILED);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_retries = 0;
        ESP_LOGI(TAG, "Connected! IP=%s", s_ip_str);
        if (s_evg) xEventGroupSetBits(s_evg, BIT_GOT_IP);
    }
}

esp_err_t byok_wifi_init(void) {
    if (s_inited) return ESP_OK;
    if (!s_evg) s_evg = xEventGroupCreate();

    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;

    if (!s_netif) s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&cfg);
    if (e != ESP_OK) return e;

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_evt_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_evt_handler, NULL);

    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    e = esp_wifi_start();
    if (e != ESP_OK) return e;
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM); // Required for Wi-Fi + BLE coexistence

    s_inited = true;
    return ESP_OK;
}

void byok_wifi_deinit(void) {
    if (!s_inited) return;
    s_retries = 99;
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_evt_handler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_evt_handler);
    esp_wifi_deinit();
    s_connected = false;
    s_ip_str[0] = 0;
    s_ssid_str[0] = 0;
    s_inited = false;
}

bool byok_wifi_is_enabled(void) {
    return s_inited;
}

int byok_wifi_scan(byok_wifi_ap_t *out, int max_aps) {
    if (!out || max_aps <= 0) return 0;
    if (byok_wifi_init() != ESP_OK) return 0;

    wifi_scan_config_t sc = {.show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return 0;

    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n == 0) return 0;
    if (n > 24) n = 24;

    wifi_ap_record_t *recs = calloc(n, sizeof(wifi_ap_record_t));
    if (!recs) return 0;
    esp_wifi_scan_get_ap_records(&n, recs);

    int cnt = 0;
    for (int i = 0; i < n && cnt < max_aps; i++) {
        if (!recs[i].ssid[0]) continue;
        // Deduplicate SSIDs (records are sorted by RSSI descending)
        bool dup = false;
        for (int j = 0; j < cnt; j++) {
            if (strcmp(out[j].ssid, (const char *)recs[i].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        snprintf(out[cnt].ssid, sizeof(out[cnt].ssid), "%s", (const char *)recs[i].ssid);
        out[cnt].rssi = recs[i].rssi;
        out[cnt].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
        cnt++;
    }
    free(recs);
    return cnt;
}

esp_err_t byok_wifi_connect(const char *ssid, const char *password, int timeout_ms) {
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;
    esp_err_t e = byok_wifi_init();
    if (e != ESP_OK) return e;

    esp_wifi_disconnect();
    xEventGroupClearBits(s_evg, BIT_GOT_IP | BIT_FAILED);
    s_connected = false;
    s_retries = 0;

    wifi_config_t wc = {0};
    snprintf((char *)wc.sta.ssid, sizeof(wc.sta.ssid), "%s", ssid);
    if (password) snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s", password);
    wc.sta.threshold.authmode = (password && password[0]) ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;

    e = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (e != ESP_OK) return e;

    snprintf(s_ssid_str, sizeof(s_ssid_str), "%s", ssid);
    e = esp_wifi_connect();
    if (e != ESP_OK) return e;

    EventBits_t bits = xEventGroupWaitBits(s_evg, BIT_GOT_IP | BIT_FAILED, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : 10000));
    if (bits & BIT_GOT_IP) return ESP_OK;
    return ESP_FAIL;
}

void byok_wifi_disconnect(void) {
    if (!s_inited) return;
    s_retries = 99;
    esp_wifi_disconnect();
    s_connected = false;
    s_ip_str[0] = 0;
}

static void add_cred_unique(byok_wifi_cred_t *out, int *cnt, int max_creds,
                            const char *ssid, const char *pass) {
    if (!ssid || !ssid[0] || *cnt >= max_creds) return;
    for (int i = 0; i < *cnt; i++) {
        if (strcmp(out[i].ssid, ssid) == 0) return;
    }
    snprintf(out[*cnt].ssid, sizeof(out[*cnt].ssid), "%s", ssid);
    snprintf(out[*cnt].password, sizeof(out[*cnt].password), "%s", pass ? pass : "");
    (*cnt)++;
}

int byok_wifi_load_creds(byok_wifi_cred_t *out, int max_creds) {
    if (!out || max_creds <= 0) return 0;
    int cnt = 0;

    // 1. Load from /sdcard/config/wifi.json (highest priority so editing on SD works immediately!)
    if (byok_sd_is_mounted()) {
        FILE *f = fopen(BYOK_WIFI_CONFIG_PATH, "rb");
        if (f) {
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
                        if (cJSON_IsArray(root)) {
                            int n = cJSON_GetArraySize(root);
                            for (int i = 0; i < n; i++) {
                                cJSON *it = cJSON_GetArrayItem(root, i);
                                cJSON *js = cJSON_GetObjectItem(it, "ssid");
                                cJSON *jp = cJSON_GetObjectItem(it, "password");
                                if (cJSON_IsString(js)) {
                                    add_cred_unique(out, &cnt, max_creds, js->valuestring,
                                                    cJSON_IsString(jp) ? jp->valuestring : "");
                                }
                            }
                        } else if (cJSON_IsObject(root)) {
                            cJSON *nets = cJSON_GetObjectItem(root, "networks");
                            if (cJSON_IsArray(nets)) {
                                int n = cJSON_GetArraySize(nets);
                                for (int i = 0; i < n; i++) {
                                    cJSON *it = cJSON_GetArrayItem(nets, i);
                                    cJSON *js = cJSON_GetObjectItem(it, "ssid");
                                    cJSON *jp = cJSON_GetObjectItem(it, "password");
                                    if (cJSON_IsString(js)) {
                                        add_cred_unique(out, &cnt, max_creds, js->valuestring,
                                                        cJSON_IsString(jp) ? jp->valuestring : "");
                                    }
                                }
                            } else {
                                cJSON *js = cJSON_GetObjectItem(root, "ssid");
                                cJSON *jp = cJSON_GetObjectItem(root, "password");
                                if (cJSON_IsString(js)) {
                                    add_cred_unique(out, &cnt, max_creds, js->valuestring,
                                                    cJSON_IsString(jp) ? jp->valuestring : "");
                                }
                            }
                        }
                        cJSON_Delete(root);
                    }
                    free(buf);
                }
            }
            fclose(f);
        }
    }

    // 2. Also load last saved credential from NVS
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char ssid[33] = {0}, pass[65] = {0};
        size_t sl = sizeof(ssid), pl = sizeof(pass);
        if (nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK && ssid[0]) {
            nvs_get_str(h, "pass", pass, &pl);
            add_cred_unique(out, &cnt, max_creds, ssid, pass);
        }
        nvs_close(h);
    }
    return cnt;
}

esp_err_t byok_wifi_save_cred(const char *ssid, const char *password) {
    if (!ssid || !ssid[0]) return ESP_ERR_INVALID_ARG;

    // Save to NVS
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", password ? password : "");
        nvs_commit(h);
        nvs_close(h);
    }

    // Also update /sdcard/config/wifi.json if SD mounted
    if (byok_sd_is_mounted()) {
        byok_sd_ensure_dirs();
        byok_wifi_cred_t existing[8];
        int n = byok_wifi_load_creds(existing, 8);
        cJSON *arr = cJSON_CreateArray();
        // Put newest first
        cJSON *first = cJSON_CreateObject();
        cJSON_AddStringToObject(first, "ssid", ssid);
        cJSON_AddStringToObject(first, "password", password ? password : "");
        cJSON_AddItemToArray(arr, first);
        for (int i = 0; i < n; i++) {
            if (strcmp(existing[i].ssid, ssid) == 0) continue;
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "ssid", existing[i].ssid);
            cJSON_AddStringToObject(o, "password", existing[i].password);
            cJSON_AddItemToArray(arr, o);
        }
        char *txt = cJSON_Print(arr);
        if (txt) {
            FILE *f = fopen(BYOK_WIFI_CONFIG_PATH, "wb");
            if (f) {
                fwrite(txt, 1, strlen(txt), f);
                fclose(f);
            }
            free(txt);
        }
        cJSON_Delete(arr);
    }
    return ESP_OK;
}

esp_err_t byok_wifi_autoconnect(int timeout_ms, char *connected_ssid, size_t ssid_len) {
    byok_wifi_cred_t creds[8];
    int n = byok_wifi_load_creds(creds, 8);
    if (n == 0) return ESP_ERR_NOT_FOUND;

    // Try each credential in order (SD wifi.json first, then NVS)
    int per_try = timeout_ms / (n > 3 ? 3 : n);
    if (per_try < 4500) per_try = 4500;
    for (int i = 0; i < n && i < 3; i++) {
        if (strcmp(creds[i].ssid, "YOUR_WIFI_SSID") == 0) continue;
        ESP_LOGI(TAG, "Auto-connecting to '%s'...", creds[i].ssid);
        if (byok_wifi_connect(creds[i].ssid, creds[i].password, per_try) == ESP_OK) {
            if (connected_ssid && ssid_len) {
                snprintf(connected_ssid, ssid_len, "%s", creds[i].ssid);
            }
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

bool byok_wifi_is_connected(void) { return s_connected; }

bool byok_wifi_get_ip(char *buf, size_t len) {
    if (!s_connected || !s_ip_str[0]) return false;
    snprintf(buf, len, "%s", s_ip_str);
    return true;
}

bool byok_wifi_get_ssid(char *buf, size_t len) {
    if (!s_connected || !s_ssid_str[0]) return false;
    snprintf(buf, len, "%s", s_ssid_str);
    return true;
}

int byok_wifi_get_rssi(void) {
    if (!s_connected) return -100;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) return ap.rssi;
    return -100;
}
