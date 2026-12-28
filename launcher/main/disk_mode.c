// M5Stack PaperMono-Lite USB-C Mass Storage (Disk Mode) over 4-bit SDMMC + TinyUSB MSC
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

    if (!byok_sd_is_inserted()) {
        ESP_LOGW(TAG, "No MicroSD inserted");
        return ESP_ERR_NOT_FOUND;
    }

    // Power on MicroSD card via M5IOE1 P14
    m5p_sd_power(true);

    static sdmmc_host_t host;
    host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT; // 20 MHz rock-solid 4-bit SDMMC

    static sdmmc_slot_config_t slot;
    slot = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();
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

    ESP_RETURN_ON_ERROR(sdmmc_host_init(), TAG, "sdmmc_host_init");
    ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(host.slot, &slot), TAG, "sdmmc_host_init_slot");
    static sdmmc_card_t raw_card;
    esp_err_t err = sdmmc_card_init(&host, &raw_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "4-bit SDMMC init failed (%s), retrying 1-bit...", esp_err_to_name(err));
        sdmmc_host_deinit();
        host.flags = SDMMC_HOST_FLAG_1BIT;
        slot.width = 1;
        ESP_RETURN_ON_ERROR(sdmmc_host_init(), TAG, "sdmmc_host_init(1b)");
        ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(host.slot, &slot), TAG, "sdmmc_host_init_slot(1b)");
        ESP_RETURN_ON_ERROR(sdmmc_card_init(&host, &raw_card), TAG, "sdmmc_card_init(1b)");
    }

    const tinyusb_msc_sdmmc_config_t mcfg = {.card = &raw_card};
    ESP_RETURN_ON_ERROR(tinyusb_msc_storage_init_sdmmc(&mcfg), TAG, "tinyusb_msc_storage_init_sdmmc");

    const tinyusb_config_t tcfg = {0};
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tcfg), TAG, "tinyusb_driver_install");

    ESP_LOGI(TAG, "PaperMono-Lite USB Disk Mode active!");
    return ESP_OK;
}
