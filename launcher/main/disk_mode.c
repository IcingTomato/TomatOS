#include "byok_bsp.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "sdmmc_cmd.h"
#include "tinyusb.h"
#include "tusb_msc_storage.h"

static const char *TAG = "disk_mode";

esp_err_t byok_sd_enter_disk_mode(void) {
    byok_sd_unmount();

    static sdmmc_host_t host;
    host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_1;
    host.flags = SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz = 40000;

    static sdmmc_slot_config_t slot;
    slot = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = BYOK_GPIO_SD_CLK;
    slot.cmd = BYOK_GPIO_SD_CMD;
    slot.d0  = BYOK_GPIO_SD_D0;
    slot.cd  = SDMMC_SLOT_NO_CD;
    slot.wp  = SDMMC_SLOT_NO_WP;

    ESP_RETURN_ON_ERROR(sdmmc_host_init(), TAG, "sdmmc_host_init");
    ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(host.slot, &slot), TAG, "sdmmc_host_init_slot");
    static sdmmc_card_t raw_card;
    ESP_RETURN_ON_ERROR(sdmmc_card_init(&host, &raw_card), TAG, "sdmmc_card_init");

    const tinyusb_msc_sdmmc_config_t mcfg = {.card = &raw_card};
    ESP_RETURN_ON_ERROR(tinyusb_msc_storage_init_sdmmc(&mcfg), TAG, "tinyusb_msc_storage_init_sdmmc");

    const tinyusb_config_t tcfg = {0};
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tcfg), TAG, "tinyusb_driver_install");

    ESP_LOGI(TAG, "USB Disk Mode active!");
    return ESP_OK;
}
