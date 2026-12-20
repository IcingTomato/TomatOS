#pragma once

#include <stdbool.h>
#include <stdint.h>

#define VIZ1090_CONFIG_PATH  "/sdcard/config/viz1090.json"
#define ADSB_MAX_AC          48
#define ADSB_TRAIL_LEN       12
#define ADSB_SECTOR_COUNT    11

typedef struct {
    const char *code;
    const char *label;
    double      lat;
    double      lon;
} adsb_sector_preset_t;

typedef struct {
    float lat;
    float lon;
} adsb_trail_pt_t;

typedef struct {
    char            hex[8];        // 24-bit ICAO hex
    char            callsign[10];  // Trimmed flight callsign (or hex fallback)
    char            reg[10];       // Registration e.g. JA835J
    char            type_code[6];  // ICAO aircraft type e.g. B789, A321
    char            squawk[6];     // 4-digit squawk
    char            orig[6];       // Origin IATA e.g. PEK, XIY
    char            dest[6];       // Destination IATA e.g. PVG, SHA
    double          lat;
    double          lon;
    float           dist_nm;       // Great-circle/local tangent distance from center
    float           brg_deg;       // Bearing from center (0=N, 90=E)
    int32_t         alt_ft;        // Barometric altitude in ft (-1 = unknown)
    bool            on_ground;
    float           gs_kt;         // Ground speed in knots
    float           track_deg;     // True heading / ground track (0..359)
    bool            has_track;
    int32_t         vrate_fpm;     // Vertical rate in ft/min
    bool            is_military;
    bool            is_emergency;
    adsb_trail_pt_t trail[ADSB_TRAIL_LEN];
    int             trail_len;
} adsb_aircraft_t;

typedef struct {
    adsb_aircraft_t ac[ADSB_MAX_AC];
    int             count;         // Aircraft stored (<= ADSB_MAX_AC, sorted by dist_nm)
    int             total_raw;     // Total aircraft seen in response
    double          center_lat;
    double          center_lon;
    int             range_nm;
    int             sector_idx;    // 0=AUTO/CUSTOM, 1..9=hubs, -1=LAN dump1090
    char            sector_code[12];
    char            source_name[16];
    char            status[32];
    bool            wifi_online;
    bool            fetching;
    bool            has_fix;
    uint32_t        seq;
    int64_t         last_ok_ms;
} adsb_snapshot_t;

const adsb_sector_preset_t *adsb_get_preset(int idx);
bool adsb_has_lan_source(void);

void adsb_net_start(int init_sector, int init_range_nm);
void adsb_net_stop(void);
void adsb_net_get_snapshot(adsb_snapshot_t *out);
void adsb_net_set_sector(int sector_idx);   // -1 for LAN (if configured), 0..ADSB_SECTOR_COUNT-1
void adsb_net_set_range(int range_nm);
void adsb_net_trigger_refresh(void);
