#include "byok_bsp.h"
#include <sys/stat.h>
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sdmmc_cmd.h"

static const char *TAG = "byok_sd";
static sdmmc_card_t *s_card = NULL;

esp_err_t byok_sd_mount(void) {
    if (s_card) return ESP_OK;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.flags = SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz = 40000;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = BYOK_GPIO_SD_CLK;
    slot.cmd = BYOK_GPIO_SD_CMD;
    slot.d0  = BYOK_GPIO_SD_D0;
    slot.cd  = SDMMC_SLOT_NO_CD;
    slot.wp  = SDMMC_SLOT_NO_WP;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(BYOK_SD_MOUNT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        s_card = NULL;
        return err;
    }
    ESP_LOGI(TAG, "SD mounted: %s (%llu MB)", s_card->cid.name,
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
}

