// BLE HID keyboard host for BYOK (NimBLE + esp_hidh, Just Works bonding in NVS).
// Adapted from MIT-licensed OYOBYOK (Copyright (c) 2026 Deepansh Khurana).

#include "byok_bsp.h"
#include "sdkconfig.h"

#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "esp_hid_gap.h"
#include <string.h>
#include "esp_coexist.h"
#include "esp_hidh.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"

extern void ble_store_config_init(void);

static const char *TAG = "byok_ble_kb";

static QueueHandle_t s_q = NULL;
static esp_hidh_dev_t *s_dev = NULL;
static char s_name[64];
static uint8_t s_prev[6];

#define REPEAT_DELAY_MS 380
#define REPEAT_RATE_MS  40
static esp_timer_handle_t s_rep_timer = NULL;
static uint8_t s_rep_usage = 0, s_rep_mod = 0;
static int64_t s_rep_next_us = 0;

static uint8_t s_conn_bda[6];
static uint8_t s_conn_type = 0;
static volatile bool s_want_conn = false;
static volatile bool s_conn_task_running = false;
static volatile bool s_scanning = false;
static volatile bool s_reconnect_by_name = false;
static volatile bool s_fresh_pair_next = false;
static bool s_ble_inited = false;
static volatile bool s_ble_enabled = false;

static bool find_active_ble_conn(struct ble_gap_conn_desc *out) {
    ble_addr_t a;
    a.type = s_conn_type;
    memcpy(a.val, s_conn_bda, 6);
    if (ble_gap_conn_find_by_addr(&a, out) == 0) return true;
    // Fallback for keyboards using Resolvable Private Addresses (RPA)
    for (uint16_t h = 0; h < 4; h++) {
        if (ble_gap_conn_find(h, out) == 0) return true;
    }
    return false;
}

static void ble_param_tune_task(void *arg) {
    (void)arg;
    // Give keyboard 700ms to finish its own initial GATT/L2CAP negotiation
    vTaskDelay(pdMS_TO_TICKS(700));
    if (s_dev == NULL) {
        vTaskDelete(NULL);
        return;
    }
    struct ble_gap_conn_desc d;
    if (find_active_ble_conn(&d)) {
        // Coex-proof BLE HID parameters: 20-40ms interval, latency=4, 6.0s supervision timeout!
        struct ble_gap_upd_params p = {
            .itvl_min = 16,            // 20 ms
            .itvl_max = 32,            // 40 ms
            .latency = 4,              // allow skipping up to 4 events during Wi-Fi bursts
            .supervision_timeout = 600,// 6.0 seconds (prevents SSH/Wi-Fi timeout drops!)
            .min_ce_len = 0,
            .max_ce_len = 0,
        };
        int rc = ble_gap_update_params(d.conn_handle, &p);
        ESP_LOGI(TAG, "Negotiated coex-safe BLE params (handle=%u, rc=%d)", d.conn_handle, rc);
    }
    vTaskDelete(NULL);
}

#define KB_NVS_NS   "byok_kb"
#define KB_NVS_KEY  "last"
#define KB_NVS_NAME "lastname"

typedef struct {
    uint8_t bda[6];
    uint8_t type;
    char name[64];
} scan_hit_t;

static scan_hit_t s_hits[16];
static int s_nhits = 0;

static void post_bt_evt(byok_key_kind_t kind) {
    if (!s_q) return;
    byok_key_t k = {.kind = kind};
    xQueueSend(s_q, &k, 0);
}

static void emit_hid(uint8_t mod, uint8_t usage) {
    if (!s_q) return;
    byok_key_t k;
    if (byok_keymap_from_hid(mod, usage, &k)) {
        xQueueSend(s_q, &k, 0);
    }
}

static void repeat_tick(void *arg) {
    (void)arg;
    if (!s_rep_usage) return;
    int64_t now = esp_timer_get_time();
    if (now < s_rep_next_us) return;
    emit_hid(s_rep_mod, s_rep_usage);
    s_rep_next_us = now + REPEAT_RATE_MS * 1000LL;
}

static void parse_report(const uint8_t *d, int len) {
    if (len < 8) return;
    uint8_t mod = d[0];
    const uint8_t *keys = d + 2;
    int repeat_still_down = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t u = keys[i];
        if (u <= 1) continue;
        if (u == s_rep_usage) repeat_still_down = 1;
        int held = 0;
        for (int j = 0; j < 6; j++) {
            if (s_prev[j] == u) {
                held = 1;
                break;
            }
        }
        if (!held) {
            emit_hid(mod, u);
            s_rep_usage = u;
            s_rep_mod = mod;
            repeat_still_down = 1;
            s_rep_next_us = esp_timer_get_time() + REPEAT_DELAY_MS * 1000LL;
        }
    }
    if (!repeat_still_down) s_rep_usage = 0;
    else s_rep_mod = mod;
    memcpy(s_prev, keys, 6);
}

static void ensure_conn_task(void);

static void hidh_cb(void *handler_args, esp_event_base_t base, int32_t id, void *data) {
    (void)handler_args;
    (void)base;
    esp_hidh_event_t ev = (esp_hidh_event_t)id;
    esp_hidh_event_data_t *p = (esp_hidh_event_data_t *)data;
    switch (ev) {
        case ESP_HIDH_OPEN_EVENT:
            if (p->open.status == ESP_OK) {
                s_dev = p->open.dev;
                memset(s_prev, 0, sizeof(s_prev));
                s_rep_usage = 0;
                // Protect the low-duty BLE HID link (<4% airtime) from Wi-Fi/SSH bursts
                esp_coex_preference_set(ESP_COEX_PREFER_BT);
                xTaskCreatePinnedToCore(ble_param_tune_task, "ble_tune", 3072, NULL, 4, NULL, 1);
                ESP_LOGI(TAG, "BLE keyboard connected: %s", s_name);
                post_bt_evt(BYOK_KEY_EVT_BT_CONNECTED);
            } else {
                ESP_LOGW(TAG, "BLE keyboard open failed: %d", p->open.status);
                post_bt_evt(BYOK_KEY_EVT_BT_DISCONNECTED);
            }
            break;
        case ESP_HIDH_INPUT_EVENT:
            parse_report(p->input.data, p->input.length);
            break;
        case ESP_HIDH_CLOSE_EVENT:
            ESP_LOGI(TAG, "BLE keyboard disconnected (reason=%d)", p->close.reason);
            s_dev = NULL;
            s_rep_usage = 0;
            esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            post_bt_evt(BYOK_KEY_EVT_BT_DISCONNECTED);
            if (p->close.reason == 517 || p->close.reason == 518 || p->close.reason == 534) {
                s_fresh_pair_next = true;
            }
            if (s_ble_enabled && s_want_conn && !s_scanning) {
                // Try direct reconnect to bonded address first before falling back to scanning
                s_reconnect_by_name = false;
                ensure_conn_task();
            }
            break;
        default:
            break;
    }
}

static void ble_host_task(void *param) {
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void kb_save(void) {
    nvs_handle_t h;
    if (nvs_open(KB_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t rec[7];
    memcpy(rec, s_conn_bda, 6);
    rec[6] = s_conn_type;
    nvs_set_blob(h, KB_NVS_KEY, rec, sizeof(rec));
    nvs_set_str(h, KB_NVS_NAME, s_name[0] ? s_name : "(keyboard)");
    nvs_commit(h);
    nvs_close(h);
}

static bool kb_load(void) {
    nvs_handle_t h;
    if (nvs_open(KB_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t rec[7];
    size_t n = sizeof(rec);
    bool ok = (nvs_get_blob(h, KB_NVS_KEY, rec, &n) == ESP_OK && n == 7);
    if (ok) {
        memcpy(s_conn_bda, rec, 6);
        s_conn_type = rec[6];
        size_t nl = sizeof(s_name);
        if (nvs_get_str(h, KB_NVS_NAME, s_name, &nl) != ESP_OK) {
            snprintf(s_name, sizeof(s_name), "(keyboard)");
        }
    }
    nvs_close(h);
    return ok;
}

static void drop_stale_dev(void) {
    if (s_dev) {
        esp_hidh_dev_close(s_dev);
        s_dev = NULL;
    }
}

static void ble_sec_kicker(void *arg) {
    (void)arg;
    ble_addr_t a;
    a.type = s_conn_type;
    memcpy(a.val, s_conn_bda, 6);
    int stalls = 0;
    for (int i = 0; i < 100 && s_dev == NULL; i++) {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find_by_addr(&a, &d) == 0) {
            if (d.sec_state.encrypted) {
                const uint8_t *id = d.peer_id_addr.val;
                int id_ok = d.peer_id_addr.type <= 1 && (id[0] | id[1] | id[2] | id[3] | id[4] | id[5]);
                if (id_ok && memcmp(s_conn_bda, id, 6) != 0) {
                    memcpy(s_conn_bda, id, 6);
                    s_conn_type = d.peer_id_addr.type;
                    kb_save();
                }
                break;
            }
            int rc = ble_gap_security_initiate(d.conn_handle);
            if (++stalls >= 4 && s_dev == NULL) {
                ESP_LOGW(TAG, "Pairing stalled (rc=%d), resetting bond", rc);
                s_fresh_pair_next = true;
                ble_gap_terminate(d.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1500));
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    vTaskDelete(NULL);
}

static bool kb_scan_find_saved(const char *want_name, const uint8_t want_bda[6],
                               uint8_t out_bda[6], uint8_t *out_type) {
    size_t n = 0;
    esp_hid_scan_result_t *res = NULL;
    if (esp_hid_scan(3, &n, &res) != ESP_OK) return false;
    bool found = false;
    for (esp_hid_scan_result_t *r = res; r; r = r->next) {
        if (r->transport != ESP_HID_TRANSPORT_BLE) continue;
        bool bda_match = want_bda && (memcmp(r->bda, want_bda, 6) == 0);
        bool name_match = (want_name && want_name[0] && r->name && strcmp(r->name, want_name) == 0);
        if (bda_match || name_match) {
            memcpy(out_bda, r->bda, 6);
            *out_type = r->ble.addr_type;
            found = true;
            break;
        }
    }
    if (res) esp_hid_scan_results_free(res);
    return found;
}

static void ble_conn_task(void *arg) {
    (void)arg;
    s_conn_task_running = true;
    int attempt = 0;
    while (s_want_conn && s_dev == NULL && !s_scanning) {
        // Alternate: direct bonded open (attempt 0, 2, 4...) vs scan-by-BDA/name (attempt 1, 3, 5...)
        bool do_scan = s_reconnect_by_name && ((attempt & 1) == 1);
        if (do_scan) {
            uint8_t bda[6], type;
            if (kb_scan_find_saved(s_name, s_conn_bda, bda, &type)) {
                memcpy(s_conn_bda, bda, 6);
                s_conn_type = type;
            } else {
                attempt++;
                int wait_slots = (attempt > 4) ? 10 : 5;
                for (int i = 0; i < wait_slots && s_want_conn && s_dev == NULL && !s_scanning; i++) {
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                continue;
            }
        }
        if (s_fresh_pair_next) {
            ble_addr_t a;
            a.type = s_conn_type;
            memcpy(a.val, s_conn_bda, 6);
            ble_gap_unpair(&a);
            ble_store_clear();
            s_fresh_pair_next = false;
        }
        xTaskCreatePinnedToCore(ble_sec_kicker, "ble_seck", 4096, NULL, 5, NULL, 1);
        esp_coex_preference_set(ESP_COEX_PREFER_BT);
        esp_hidh_dev_open(s_conn_bda, ESP_HID_TRANSPORT_BLE, s_conn_type);
        if (s_dev) break;
        esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        attempt++;
        // After first direct attempt fails, enable alternating scan fallback
        s_reconnect_by_name = true;
        int wait_slots = (attempt <= 2) ? 3 : ((attempt <= 5) ? 6 : 10);
        for (int i = 0; i < wait_slots && s_want_conn && s_dev == NULL && !s_scanning; i++) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
    s_conn_task_running = false;
    vTaskDelete(NULL);
}

static void ensure_conn_task(void) {
    if (!s_conn_task_running) {
        xTaskCreatePinnedToCore(ble_conn_task, "ble_conn", 6144, NULL, 5, NULL, 1);
    }
}

esp_err_t byok_ble_kb_init(QueueHandle_t key_q) {
    s_q = key_q;
    if (s_ble_inited) {
        s_ble_enabled = true;
        return ESP_OK;
    }
    esp_err_t r = esp_hid_gap_init(HIDH_BLE_MODE);
    if (r != ESP_OK) return r;
    esp_hidh_config_t cfg = {.callback = hidh_cb, .event_stack_size = 4096, .callback_arg = NULL};
    r = esp_hidh_init(&cfg);
    if (r != ESP_OK) return r;

    const esp_timer_create_args_t ta = {.callback = repeat_tick, .name = "kbrepeat"};
    if (esp_timer_create(&ta, &s_rep_timer) == ESP_OK) {
        esp_timer_start_periodic(s_rep_timer, REPEAT_RATE_MS * 1000 / 2);
    }

    ble_hs_cfg.sm_io_cap         = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding        = 1;
    ble_hs_cfg.sm_mitm           = 0;
    ble_hs_cfg.sm_sc             = 1;
    ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    r = esp_nimble_enable(ble_host_task);
    if (r == ESP_OK) {
        s_ble_inited = true;
        s_ble_enabled = true;
    }
    return r;
}

esp_err_t byok_ble_kb_enable(QueueHandle_t key_q) {
    esp_err_t r = byok_ble_kb_init(key_q);
    if (r != ESP_OK) return r;
    s_ble_enabled = true;
    byok_ble_kb_autoreconnect();
    return ESP_OK;
}

void byok_ble_kb_disable(void) {
    s_ble_enabled = false;
    s_want_conn = false;
    s_rep_usage = 0;
    if (!s_ble_inited) return;
    ble_gap_conn_cancel();
    ble_gap_disc_cancel();
    for (int i = 0; i < 60 && s_conn_task_running; i++) vTaskDelay(pdMS_TO_TICKS(50));
    drop_stale_dev();
    struct ble_gap_conn_desc d;
    if (find_active_ble_conn(&d)) {
        ble_gap_terminate(d.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    post_bt_evt(BYOK_KEY_EVT_BT_DISCONNECTED);
}

bool byok_ble_kb_is_enabled(void) { return s_ble_enabled; }

int byok_ble_kb_scan(int seconds) {
    if (!s_ble_inited) return 0;
    size_t n = 0;
    esp_hid_scan_result_t *res = NULL;
    s_nhits = 0;
    s_want_conn = false;
    s_scanning = true;
    ble_gap_conn_cancel();
    for (int i = 0; i < 160 && s_conn_task_running; i++) vTaskDelay(pdMS_TO_TICKS(50));

    esp_err_t sr = esp_hid_scan(seconds, &n, &res);
    s_scanning = false;
    if (sr != ESP_OK) return 0;

    for (esp_hid_scan_result_t *r = res; r && s_nhits < 16; r = r->next) {
        if (r->transport != ESP_HID_TRANSPORT_BLE) continue;
        scan_hit_t *h = &s_hits[s_nhits++];
        memcpy(h->bda, r->bda, 6);
        h->type = r->ble.addr_type;
        snprintf(h->name, sizeof(h->name), "%s", r->name ? r->name : "(keyboard)");
    }
    if (res) esp_hid_scan_results_free(res);
    return s_nhits;
}

const char *byok_ble_kb_scan_name(int index) {
    return (index >= 0 && index < s_nhits) ? s_hits[index].name : "";
}

esp_err_t byok_ble_kb_connect_index(int index) {
    if (!s_ble_inited) return ESP_ERR_INVALID_STATE;
    if (index < 0 || index >= s_nhits) return ESP_ERR_INVALID_ARG;
    s_want_conn = false;
    ble_gap_conn_cancel();
    for (int k = 0; k < 20 && s_conn_task_running; k++) vTaskDelay(pdMS_TO_TICKS(50));
    drop_stale_dev();
    snprintf(s_name, sizeof(s_name), "%s", s_hits[index].name);
    memcpy(s_conn_bda, s_hits[index].bda, 6);
    s_conn_type = s_hits[index].type;
    if (s_ble_inited) {
        ble_addr_t a;
        a.type = s_conn_type;
        memcpy(a.val, s_conn_bda, 6);
        ble_gap_unpair(&a);
    }
    kb_save();
    s_reconnect_by_name = false;
    s_want_conn = true;
    ensure_conn_task();
    return ESP_OK;
}

void byok_ble_kb_autoreconnect(void) {
    if (!s_ble_inited || !s_ble_enabled) return;
    if (kb_load()) {
        drop_stale_dev();
        s_reconnect_by_name = false; // direct open to bonded identity address first!
        s_want_conn = true;
        ensure_conn_task();
    }
}

bool byok_ble_kb_has_saved(char *name_buf, size_t name_len) {
    nvs_handle_t h;
    if (nvs_open(KB_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t rec[7];
    size_t n = sizeof(rec);
    bool ok = (nvs_get_blob(h, KB_NVS_KEY, rec, &n) == ESP_OK && n == 7);
    if (ok && name_buf && name_len) {
        size_t nl = name_len;
        if (nvs_get_str(h, KB_NVS_NAME, name_buf, &nl) != ESP_OK) {
            snprintf(name_buf, name_len, "(keyboard)");
        }
    }
    nvs_close(h);
    return ok;
}

void byok_ble_kb_forget_saved(void) {
    s_want_conn = false;
    drop_stale_dev();
    nvs_handle_t h;
    if (nvs_open(KB_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    if (s_ble_inited) {
        ble_addr_t a;
        a.type = s_conn_type;
        memcpy(a.val, s_conn_bda, 6);
        ble_gap_unpair(&a);
    }
}

bool byok_ble_kb_is_connected(void) { return s_dev != NULL; }
const char *byok_ble_kb_connected_name(void) { return s_name; }

void byok_ble_kb_set_wifi_priority(bool prefer_wifi) {
    // CRITICAL: Never switch to ESP_COEX_PREFER_WIFI while a BLE keyboard is connected!
    // BLE HID uses <4% airtime (every 20-40ms) and drops on supervision timeout if starved,
    // whereas TCP/SSH seamlessly retransmits on the remaining >95% Wi-Fi airtime.
    if (s_dev != NULL) {
        esp_coex_preference_set(ESP_COEX_PREFER_BT);
        return;
    }
    esp_coex_preference_set(prefer_wifi ? ESP_COEX_PREFER_WIFI : ESP_COEX_PREFER_BALANCE);
}

#else

esp_err_t   byok_ble_kb_init(QueueHandle_t key_q) { (void)key_q; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t   byok_ble_kb_enable(QueueHandle_t key_q) { (void)key_q; return ESP_ERR_NOT_SUPPORTED; }
void        byok_ble_kb_disable(void) {}
bool        byok_ble_kb_is_enabled(void) { return false; }
int         byok_ble_kb_scan(int seconds) { (void)seconds; return 0; }
const char *byok_ble_kb_scan_name(int index) { (void)index; return ""; }
esp_err_t   byok_ble_kb_connect_index(int index) { (void)index; return ESP_ERR_NOT_SUPPORTED; }
void        byok_ble_kb_autoreconnect(void) {}
bool        byok_ble_kb_has_saved(char *name_buf, size_t name_len) { (void)name_buf; (void)name_len; return false; }
void        byok_ble_kb_forget_saved(void) {}
bool        byok_ble_kb_is_connected(void) { return false; }
const char *byok_ble_kb_connected_name(void) { return ""; }
void        byok_ble_kb_set_wifi_priority(bool prefer_wifi) { (void)prefer_wifi; }

#endif
