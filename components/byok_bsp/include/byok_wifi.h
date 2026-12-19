#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BYOK_WIFI_CONFIG_PATH "/sdcard/config/wifi.json"

typedef struct {
    char ssid[33];
    char password[65];
} byok_wifi_cred_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
} byok_wifi_ap_t;

esp_err_t byok_wifi_init(void);
void      byok_wifi_deinit(void);

// Scan nearby APs (blocks ~2-3s)
int       byok_wifi_scan(byok_wifi_ap_t *out, int max_aps);

// Connect to a specific network (blocks up to timeout_ms)
esp_err_t byok_wifi_connect(const char *ssid, const char *password, int timeout_ms);
void      byok_wifi_disconnect(void);

// Save/load credentials (synced to BOTH NVS and /sdcard/config/wifi.json when SD is mounted!)
int       byok_wifi_load_creds(byok_wifi_cred_t *out, int max_creds);
esp_err_t byok_wifi_save_cred(const char *ssid, const char *password);

// Auto-connect to the best available saved network from NVS / wifi.json
esp_err_t byok_wifi_autoconnect(int timeout_ms, char *connected_ssid, size_t ssid_len);

// Live status
bool      byok_wifi_is_enabled(void);
bool      byok_wifi_is_connected(void);
bool      byok_wifi_get_ip(char *buf, size_t len);
bool      byok_wifi_get_ssid(char *buf, size_t len);
int       byok_wifi_get_rssi(void);
