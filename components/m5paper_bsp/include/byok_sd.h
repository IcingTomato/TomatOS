#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define BYOK_SD_MOUNT "/sdcard"

esp_err_t byok_sd_mount(void);
void      byok_sd_unmount(void);
bool      byok_sd_is_mounted(void);
bool      byok_sd_is_inserted(void);
bool      byok_sd_space_mb(uint32_t *total_mb, uint32_t *free_mb);

// Ensure /sdcard/apps, /sdcard/config, /sdcard/keys, /sdcard/books, /sdcard/Fonts exist
void      byok_sd_ensure_dirs(void);

// Power on MicroSD rail via M5IOE1 P14 (used by both mount and USB Disk Mode)
esp_err_t m5p_sd_power(bool enable);

// Switch USB-C to Mass Storage (U-Disk) exposing the microSD card to Mac/PC.
esp_err_t byok_sd_enter_disk_mode(void);
