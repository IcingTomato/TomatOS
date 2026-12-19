// LovyanLauncher-style SD Card App Loader for BYOK (ESP32-S3)
// Scans /sdcard/apps/*.bin, verifies ESP32-S3 app header, caches ota_0 identity in NVS
// for instant re-launch, or streams the binary into ota_0 and reboots.

#include "byok_bsp.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "byok_ota";

#define LAUNCH_NVS_NS "byok_ota"

typedef struct {
    char path[128];
    uint32_t size;
    int64_t mtime;
} ota_cache_rec_t;

static bool load_ota_cache(ota_cache_rec_t *rec) {
    nvs_handle_t h;
    if (nvs_open(LAUNCH_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof(*rec);
    bool ok = (nvs_get_blob(h, "ota0", rec, &n) == ESP_OK && n == sizeof(*rec));
    nvs_close(h);
    return ok;
}

static void save_ota_cache(const char *path, uint32_t size, int64_t mtime) {
    ota_cache_rec_t rec = {0};
    snprintf(rec.path, sizeof(rec.path), "%s", path);
    rec.size = size;
    rec.mtime = mtime;
    nvs_handle_t h;
    if (nvs_open(LAUNCH_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "ota0", &rec, sizeof(rec));
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool has_bin_ext(const char *name) {
    size_t l = strlen(name);
    if (l < 5) return false;
    const char *e = name + l - 4;
    return (e[0] == '.' && (e[1] == 'b' || e[1] == 'B') &&
            (e[2] == 'i' || e[2] == 'I') && (e[3] == 'n' || e[3] == 'N'));
}

static void load_optional_json(byok_app_entry_t *entry) {
    char jpath[144];
    snprintf(jpath, sizeof(jpath), "%s", entry->path);
    size_t l = strlen(jpath);
    if (l >= 4) strcpy(jpath + l - 4, ".json");
    FILE *f = fopen(jpath, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0 && sz < 4096) {
        char *buf = malloc((size_t)sz + 1);
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, f);
            buf[rd] = 0;
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *jn = cJSON_GetObjectItem(root, "name");
                cJSON *jd = cJSON_GetObjectItem(root, "desc");
                if (cJSON_IsString(jn) && jn->valuestring[0]) {
                    if (strcmp(jn->valuestring, "BYOK Stock OS") == 0) {
                        snprintf(entry->name, sizeof(entry->name), "Origin FW");
                    } else {
                        snprintf(entry->name, sizeof(entry->name), "%s", jn->valuestring);
                    }
                }
                if (cJSON_IsString(jd) && jd->valuestring[0]) {
                    snprintf(entry->desc, sizeof(entry->desc), "%s", jd->valuestring);
                }
                cJSON_Delete(root);
            }
            free(buf);
        }
    }
    fclose(f);
}

static int cmp_entries(const void *a, const void *b) {
    const byok_app_entry_t *ea = (const byok_app_entry_t *)a;
    const byok_app_entry_t *eb = (const byok_app_entry_t *)b;
    return strcmp(ea->filename, eb->filename);
}

int byok_ota_scan_apps(byok_app_entry_t *out, int max_entries) {
    if (!out || max_entries <= 0 || !byok_sd_is_mounted()) return 0;

    DIR *dir = opendir(BYOK_APPS_DIR);
    if (!dir) return 0;

    ota_cache_rec_t cache = {0};
    bool have_cache = load_ota_cache(&cache);

    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    uint32_t max_sz = ota0 ? ota0->size : 0x300000;

    int count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && count < max_entries) {
        if (de->d_name[0] == '.') continue;
        if (!has_bin_ext(de->d_name)) continue;

        byok_app_entry_t *e = &out[count];
        memset(e, 0, sizeof(*e));
        snprintf(e->filename, sizeof(e->filename), "%.63s", de->d_name);
        snprintf(e->path, sizeof(e->path), "%s/%.110s", BYOK_APPS_DIR, de->d_name);

        struct stat st;
        if (stat(e->path, &st) != 0 || st.st_size < 512) continue;
        e->size_bytes = (uint32_t)st.st_size;
        e->mtime = (int64_t)st.st_mtime;

        // Default display name from filename without .bin
        snprintf(e->name, sizeof(e->name), "%.39s", de->d_name);
        size_t nl = strlen(e->name);
        if (nl > 4) e->name[nl - 4] = 0;

        // Inspect ESP32-S3 header + esp_app_desc_t
        FILE *f = fopen(e->path, "rb");
        if (f) {
            uint8_t hdr[288];
            size_t rd = fread(hdr, 1, sizeof(hdr), f);
            fclose(f);
            if (rd >= 0x20 + sizeof(esp_app_desc_t)) {
                uint16_t chip_id = (uint16_t)(hdr[12] | (hdr[13] << 8));
                if (hdr[0] == 0xE9 && chip_id == 9 && e->size_bytes <= max_sz) {
                    e->valid_esp32s3 = true;
                    const esp_app_desc_t *desc = (const esp_app_desc_t *)(hdr + 0x20);
                    if (desc->magic_word == ESP_APP_DESC_MAGIC_WORD) {
                        if (desc->project_name[0]) {
                            snprintf(e->name, sizeof(e->name), "%.31s", desc->project_name);
                        }
                        snprintf(e->version, sizeof(e->version), "%.31s", desc->version);
                        snprintf(e->desc, sizeof(e->desc), "v%.16s (%.11s)", desc->version, desc->date);
                    }
                }
            }
        }

        // Optional sidecar .json overrides display name & description
        load_optional_json(e);

        if (have_cache && e->valid_esp32s3 &&
            strcmp(cache.path, e->path) == 0 &&
            cache.size == e->size_bytes &&
            cache.mtime == e->mtime) {
            // Double check ota_0 actually contains valid app descriptor
            esp_app_desc_t cur_ota0;
            if (ota0 && esp_ota_get_partition_description(ota0, &cur_ota0) == ESP_OK) {
                e->is_cached_in_ota0 = true;
            }
        }

        count++;
    }
    closedir(dir);

    if (count > 1) qsort(out, (size_t)count, sizeof(byok_app_entry_t), cmp_entries);
    return count;
}

esp_err_t byok_ota_launch_app(const byok_app_entry_t *app, bool force_reflash,
                              byok_ota_progress_cb_t cb, char *err_buf, size_t err_len) {
    if (err_buf && err_len) err_buf[0] = 0;
    if (!app || !app->valid_esp32s3) {
        if (err_buf) snprintf(err_buf, err_len, "Not a valid ESP32-S3 .bin");
        return ESP_ERR_INVALID_ARG;
    }

    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!ota0) {
        if (err_buf) snprintf(err_buf, err_len, "ota_0 partition missing");
        return ESP_ERR_NOT_FOUND;
    }
    if (app->size_bytes > ota0->size) {
        if (err_buf) snprintf(err_buf, err_len, "App exceeds 3MB slot");
        return ESP_ERR_INVALID_SIZE;
    }

    // Fast-boot path if exact same app is already flashed in ota_0
    if (app->is_cached_in_ota0 && !force_reflash) {
        if (cb) cb(100, app->size_bytes, app->size_bytes, "Fast boot from ota_0...");
        esp_err_t e = esp_ota_set_boot_partition(ota0);
        if (e != ESP_OK) {
            if (err_buf) snprintf(err_buf, err_len, "set_boot: %s", esp_err_to_name(e));
            return e;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
        return ESP_OK;
    }

    FILE *f = fopen(app->path, "rb");
    if (!f) {
        if (err_buf) snprintf(err_buf, err_len, "Cannot open file on SD");
        return ESP_ERR_NOT_FOUND;
    }

    const size_t BUF_SZ = 16384;
    uint8_t *buf = heap_caps_malloc(BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(BUF_SZ);
    if (!buf) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_len, "Out of memory");
        return ESP_ERR_NO_MEM;
    }

    if (cb) cb(0, 0, app->size_bytes, "Erasing ota_0 slot...");
    esp_ota_handle_t ota_h = 0;
    esp_err_t err = esp_ota_begin(ota0, app->size_bytes, &ota_h);
    if (err != ESP_OK) {
        free(buf);
        fclose(f);
        if (err_buf) snprintf(err_buf, err_len, "ota_begin: %s", esp_err_to_name(err));
        return err;
    }

    uint32_t written = 0;
    int last_pct = -1;
    while (written < app->size_bytes) {
        size_t rd = fread(buf, 1, BUF_SZ, f);
        if (rd == 0) break;
        err = esp_ota_write(ota_h, buf, rd);
        if (err != ESP_OK) {
            esp_ota_abort(ota_h);
            free(buf);
            fclose(f);
            if (err_buf) snprintf(err_buf, err_len, "ota_write: %s", esp_err_to_name(err));
            return err;
        }
        written += (uint32_t)rd;
        int pct = (int)((written * 100ULL) / app->size_bytes);
        if (cb && pct != last_pct) {
            last_pct = pct;
            cb(pct, written, app->size_bytes, "Flashing from SD...");
        }
    }

    free(buf);
    fclose(f);

    if (cb) cb(100, written, app->size_bytes, "Verifying image...");
    err = esp_ota_end(ota_h);
    if (err != ESP_OK) {
        if (err_buf) snprintf(err_buf, err_len, "Verify failed: %s", esp_err_to_name(err));
        return err;
    }

    save_ota_cache(app->path, app->size_bytes, app->mtime);

    err = esp_ota_set_boot_partition(ota0);
    if (err != ESP_OK) {
        if (err_buf) snprintf(err_buf, err_len, "set_boot: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Flashed %s (%lu bytes) -> rebooting into ota_0", app->path, (unsigned long)written);
    if (cb) cb(100, written, app->size_bytes, "Launching app...");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

void byok_return_to_launcher(void) {
    const esp_partition_t *fac = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if (fac) {
        ESP_LOGI(TAG, "Setting boot partition -> factory (TomatOS Launcher)");
        esp_ota_set_boot_partition(fac);
    }
    byok_gfx_toast("TomatOS", "Returning to TomatOS...", "");
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
}

bool byok_is_running_factory(void) {
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run && run->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY;
}
