// M5Stack PaperMono-Lite MicroSD (4-bit SDMMC + M5IOE1 P14 power & P1 detect) Driver

#include "byok_bsp.h"

#include <sys/stat.h>
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "m5p_sd";
static sdmmc_card_t *s_card = NULL;

esp_err_t m5p_sd_power(bool enable) {
    m5p_pm1_init();
    esp_err_t err = m5p_ioe_pin_output(M5P_IOE_TF_EN, enable);
    if (enable) vTaskDelay(pdMS_TO_TICKS(180));
    return err;
}

bool byok_sd_is_inserted(void) {
    m5p_pm1_init();
    bool ok = false;
    bool lvl = m5p_ioe_read(M5P_IOE_TF_DET, &ok);
    if (!ok) return true; // If IOE read failed transiently, allow mount attempt
    return !lvl; // LOW = card inserted
}

esp_err_t byok_sd_mount(void) {
    if (s_card) return ESP_OK;

    if (!byok_sd_is_inserted()) {
        ESP_LOGW(TAG, "No MicroSD card detected (TF_DET high)");
        return ESP_ERR_NOT_FOUND;
    }

    m5p_sd_power(true);

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 10,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT; // 20 MHz rock-solid across all cards

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk   = M5P_GPIO_SD_CLK;
    slot.cmd   = M5P_GPIO_SD_CMD;
    slot.d0    = M5P_GPIO_SD_D0;
    slot.d1    = M5P_GPIO_SD_D1;
    slot.d2    = M5P_GPIO_SD_D2;
    slot.d3    = M5P_GPIO_SD_D3;
    slot.cd    = SDMMC_SLOT_NO_CD;
    slot.wp    = SDMMC_SLOT_NO_WP;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(BYOK_SD_MOUNT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "4-bit SDMMC mount failed (%s), retrying 1-bit...", esp_err_to_name(err));
        slot.width = 1;
        host.flags = SDMMC_HOST_FLAG_1BIT;
        err = esp_vfs_fat_sdmmc_mount(BYOK_SD_MOUNT, &host, &slot, &mount_cfg, &s_card);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        s_card = NULL;
        return err;
    }

    ESP_LOGI(TAG, "SD mounted (4-bit SDMMC): %.5s (%llu MB)", s_card->cid.name,
             ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) / (1024ULL * 1024ULL));
    return ESP_OK;
}

void byok_sd_unmount(void) {
    if (!s_card) return;
    esp_vfs_fat_sdcard_unmount(BYOK_SD_MOUNT, s_card);
    s_card = NULL;
}

bool byok_sd_is_mounted(void) {
    return s_card != NULL;
}

bool byok_sd_space_mb(uint32_t *total_mb, uint32_t *free_mb) {
    if (!s_card) return false;
    FATFS *fs = NULL;
    DWORD free_clust = 0;
    if (f_getfree("0:", &free_clust, &fs) != FR_OK || !fs) return false;
    uint64_t tot_sect = (uint64_t)(fs->n_fatent - 2) * fs->csize;
    uint64_t fre_sect = (uint64_t)free_clust * fs->csize;
    uint64_t sect_sz  = fs->ssize ? fs->ssize : 512;
    if (total_mb) *total_mb = (uint32_t)((tot_sect * sect_sz) / (1024ULL * 1024ULL));
    if (free_mb)  *free_mb  = (uint32_t)((fre_sect * sect_sz) / (1024ULL * 1024ULL));
    return true;
}

void byok_sd_ensure_dirs(void) {
    if (!s_card) return;
    mkdir("/sdcard/apps", 0755);
    mkdir("/sdcard/config", 0755);
    mkdir("/sdcard/keys", 0755);
    mkdir("/sdcard/books", 0755);
    mkdir("/sdcard/Fonts", 0755);
}
