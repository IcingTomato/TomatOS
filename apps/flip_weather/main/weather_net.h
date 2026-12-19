#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define WEATHER_CONFIG_PATH "/sdcard/config/weather.json"

typedef struct {
    char  date[12]; // "YYYY-MM-DD"
    int   wmo;
    float t_max;
    float t_min;
} weather_day_t;

typedef struct {
    bool  valid;
    bool  syncing;
    bool  wifi_online;
    bool  ntp_synced;
    char  status[32];     // e.g. "OK", "Wi-Fi...", "NTP...", "Weather...", "Offline"
    char  city[32];
    int   tz_offset_sec;  // e.g. +28800 for UTC+8
    int   sync_interval_min;
    bool  use_fahrenheit;

    float temp_c;
    float feels_c;
    int   humidity;
    float wind_kmh;
    int   wmo;
    bool  is_day;

    weather_day_t days[3];
    time_t last_sync_epoch;
    int64_t next_sync_us;
} weather_state_t;

// Load config (/sdcard/config/weather.json) & NVS cache, then start background periodic sync worker.
void weather_net_start(void);
void weather_net_stop(void);

// Trigger an immediate manual Wi-Fi + NTP + Weather sync.
void weather_net_trigger_sync(void);

// Thread-safe snapshot of current state for rendering.
void weather_net_get_state(weather_state_t *out);
