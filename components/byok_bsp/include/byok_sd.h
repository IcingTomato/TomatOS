#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define BYOK_SD_MOUNT "/sdcard"

esp_err_t byok_sd_mount(void);
void      byok_sd_unmount(void);
bool      byok_sd_is_mounted(void);
bool      byok_sd_space_mb(uint32_t *total_mb, uint32_t *free_mb);

// Ensure /sdcard/apps and /sdcard/config exist
void      byok_sd_ensure_dirs(void);

// Switch USB-C to Mass Storage (U-Disk) exposing the microSD card to Mac/PC.
// Only compiled when CONFIG_TINYUSB_MSC_ENABLED=y; power-cycle or reset to exit.
esp_err_t byok_sd_enter_disk_mode(void);
