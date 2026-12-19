#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BYOK_APPS_DIR "/sdcard/apps"

typedef struct {
    char filename[64];     // e.g. "01_SSH_Terminal.bin"
    char path[128];        // e.g. "/sdcard/apps/01_SSH_Terminal.bin"
    char name[40];         // Display name (from .json or ESP app_desc or filename)
    char desc[64];         // Short description (from .json or build info)
    char version[32];      // App version string from esp_app_desc_t
    uint32_t size_bytes;
    int64_t  mtime;
    bool     valid_esp32s3;
    bool     is_cached_in_ota0;
} byok_app_entry_t;

typedef void (*byok_ota_progress_cb_t)(int pct, uint32_t written, uint32_t total, const char *stage);

// Scan /sdcard/apps/*.bin, validate ESP32-S3 headers, read optional <stem>.json metadata.
int byok_ota_scan_apps(byok_app_entry_t *out, int max_entries);

// Flash selected .bin from SD card to ota_0 (skipping flash write if already cached & !force_reflash),
// set boot partition to ota_0, and reboot! Returns error only if validation/flash failed.
esp_err_t byok_ota_launch_app(const byok_app_entry_t *app, bool force_reflash, byok_ota_progress_cb_t cb, char *err_buf, size_t err_len);

// Set boot partition back to `factory` (BYOK Launcher) and reboot immediately.
void byok_return_to_launcher(void);

// Returns true if currently running from the `factory` partition.
bool byok_is_running_factory(void);
