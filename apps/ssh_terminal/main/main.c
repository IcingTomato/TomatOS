// BYOK Portable SSH-2 Terminal (SD-loadable app for TomatOS Launcher)
// Features:
//  - Real SSH-2 interactive shell via libssh2 + mbedTLS (password, keyboard-interactive, RSA/ECDSA key)
//  - VT100/ANSI terminal emulator with 200-line PSRAM scrollback
//  - Live font switch: 60x13 (4x6 compact) <-> 40x10 (6x8 readable) + SSH PTY SIGWINCH resize
//  - BLE Wireless Keyboard + USB-Serial input + 5 physical buttons quick macro overlay
//  - Loads saved hosts from /sdcard/config/ssh_hosts.json + Quick Connect user@host

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "byok_bsp.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "ssh_client.h"
#include "vt100.h"

#define SSH_HOSTS_PATH "/sdcard/config/ssh_hosts.json"
#define MAX_HOSTS 16

typedef enum {
    SCR_HOSTS = 0,
    SCR_PROMPT,
    SCR_TERMINAL,
    SCR_OVERLAY,
} ssh_screen_t;

typedef enum {
    PROMPT_QUICK_TARGET = 0, // user@host[:port]
    PROMPT_PASSWORD,
} prompt_kind_t;

static QueueHandle_t s_key_q = NULL;
static ssh_profile_t s_hosts[MAX_HOSTS];
static int s_host_count = 0;

static ssh_screen_t s_scr = SCR_HOSTS;
static int s_sel = 0;
static int s_scroll = 0;

// Interactive prompt state
static prompt_kind_t s_prompt_kind = PROMPT_QUICK_TARGET;
static char s_prompt_title[32] = "";
static char s_prompt_hint[56] = "";
static char s_prompt_buf[96] = "";
static int  s_prompt_len = 0;
static bool s_prompt_mask = false;
static ssh_profile_t s_pending_prof;

// Terminal & SSH state
static vt100_t s_vt;
static ssh_conn_t *s_conn = NULL;
static vt_font_mode_t s_font_mode = VT_FONT_COMPACT_48X11; // default 48x11 TomatOS compact! LIGHT cycles 48x11->60x13->40x10
static int s_ov_sel = 0;

static const char *OV_ITEMS[] = {
    "Send Ctrl+C  (^C)",
    "Send Esc     (ESC)",
    "Send Tab     (TAB)",
    "Send Ctrl+D  (^D)",
    "Macro: ls -la",
    "Macro: uname -a; uptime",
    "Cycle Font (48x11/60x13/40x10)",
    "Disconnect SSH",
    "Return to TomatOS Launcher",
};
#define OV_COUNT ((int)(sizeof(OV_ITEMS) / sizeof(OV_ITEMS[0])))

static void load_hosts_json(void) {
    s_host_count = 0;
    if (!byok_sd_is_mounted()) return;
    FILE *f = fopen(SSH_HOSTS_PATH, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 16384) {
        fclose(f);
        return;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = 0;
    fclose(f);

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return;

    cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItem(root, "hosts");
    if (cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n && s_host_count < MAX_HOSTS; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            cJSON *jh = cJSON_GetObjectItem(it, "host");
            cJSON *ju = cJSON_GetObjectItem(it, "user");
            if (!cJSON_IsString(jh) || !jh->valuestring[0]) continue;
            ssh_profile_t *p = &s_hosts[s_host_count++];
            memset(p, 0, sizeof(*p));
            cJSON *jn = cJSON_GetObjectItem(it, "name");
            cJSON *jp = cJSON_GetObjectItem(it, "port");
            cJSON *jw = cJSON_GetObjectItem(it, "password");
            cJSON *jk = cJSON_GetObjectItem(it, "key");
            snprintf(p->host, sizeof(p->host), "%s", jh->valuestring);
            snprintf(p->user, sizeof(p->user), "%s", cJSON_IsString(ju) && ju->valuestring[0] ? ju->valuestring : "root");
            p->port = cJSON_IsNumber(jp) && jp->valueint > 0 ? jp->valueint : 22;
            if (cJSON_IsString(jn) && jn->valuestring[0]) {
                snprintf(p->name, sizeof(p->name), "%.39s", jn->valuestring);
            } else {
                char nm[40];
                snprintf(nm, sizeof(nm), "%.16s@%.20s", p->user, p->host);
                memcpy(p->name, nm, sizeof(p->name));
            }
            if (cJSON_IsString(jw)) snprintf(p->password, sizeof(p->password), "%s", jw->valuestring);
            if (cJSON_IsString(jk)) snprintf(p->key_path, sizeof(p->key_path), "%s", jk->valuestring);
        }
    }
    cJSON_Delete(root);
}

static void draw_topbar(const char *title) {
    byok_gfx_statusbar_icons(title,
                             byok_wifi_is_connected(),
                             byok_ble_kb_is_connected(),
                             byok_power_battery_pct(),
                             byok_power_charge_state() == BYOK_CHG_CHARGING);
}

static void draw_ssh_ptr(int x, int y) {
    static const uint8_t tri[5] = {0x4, 0x6, 0x7, 0x6, 0x4};
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 3; c++) {
            if ((tri[r] >> (2 - c)) & 1) byok_gfx_pixel(x + c, y + r, true);
        }
    }
}

static void render_hosts(void) {
    byok_gfx_clear(true);
    draw_topbar("TomatOS SSH");

    // Items: saved hosts + Quick Connect + Wi-Fi Reconnect + Return to Launcher
    int total = s_host_count + 3;
    if (s_sel >= total) s_sel = total - 1;
    if (s_sel < 0) s_sel = 0;
    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + 5) s_scroll = s_sel - 4;

    for (int row = 0; row < 5; row++) {
        int idx = s_scroll + row;
        if (idx >= total) break;
        int y = 14 + row * 10;
        if (idx == s_sel) draw_ssh_ptr(3, y);
        char line[48];
        if (idx < s_host_count) {
            snprintf(line, sizeof(line), "%.38s", s_hosts[idx].name);
        } else if (idx == s_host_count) {
            snprintf(line, sizeof(line), "Quick Connect (user@host)");
        } else if (idx == s_host_count + 1) {
            char ip[20] = "offline";
            byok_wifi_get_ip(ip, sizeof(ip));
            snprintf(line, sizeof(line), "Wi-Fi: %s", ip);
        } else {
            snprintf(line, sizeof(line), "Return to TomatOS");
        }
        byok_gfx_str_ui_max(9, y, line, BYOK_LCD_W - 8, false);
    }
    byok_gfx_scrollbar(236, 14, 50, total, 5, s_scroll);

    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    if (s_sel < s_host_count) {
        char info[64];
        snprintf(info, sizeof(info), "%.18s@%.20s:%d",
                 s_hosts[s_sel].user, s_hosts[s_sel].host, s_hosts[s_sel].port);
        byok_gfx_str_ui_max(4, 71, info, BYOK_LCD_W - 4, false);
    } else {
        byok_gfx_str_ui_max(4, 71, "EXEC:Open   PWR:TomatOS", BYOK_LCD_W - 4, false);
    }
    byok_lcd_flush();
}

static void render_prompt(void) {
    byok_gfx_clear(true);
    draw_topbar(s_prompt_title);
    byok_gfx_str_ui_max(4, 15, s_prompt_hint, BYOK_LCD_W - 4, false);

    byok_gfx_rect(4, 26, 232, 13, true);
    char disp[96];
    if (s_prompt_mask) {
        int n = s_prompt_len < 95 ? s_prompt_len : 95;
        memset(disp, '*', (size_t)n);
        disp[n] = 0;
    } else {
        snprintf(disp, sizeof(disp), "%s", s_prompt_buf);
    }
    int start = (s_prompt_len > 40) ? (s_prompt_len - 40) : 0;
    int cx = byok_gfx_str_ui_max(8, 30, disp + start, 228, false);
    if (cx < 230) byok_gfx_fill_rect(cx, 30, 4, 6, true);

    byok_gfx_str_ui_max(4, 48, "Type via BLE KB or USB Serial", BYOK_LCD_W - 4, false);
    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 71, "Enter / EXEC: OK    Esc / PWR: Cancel", BYOK_LCD_W - 4, false);
    byok_lcd_flush();
}

static void render_overlay(void) {
    vt100_render(&s_vt);
    byok_gfx_fill_rect(26, 4, 188, 72, false);
    byok_gfx_rect(26, 4, 188, 72, true);
    byok_gfx_str_ui(32, 8, "SSH QUICK MENU", false);
    byok_gfx_hline(28, 16, 184, true);

    int start = (s_ov_sel >= 5) ? (s_ov_sel - 4) : 0;
    for (int r = 0; r < 5; r++) {
        int idx = start + r;
        if (idx >= OV_COUNT) break;
        int y = 20 + r * 10;
        if (idx == s_ov_sel) draw_ssh_ptr(31, y);
        byok_gfx_str_ui_max(37, y, OV_ITEMS[idx], 210, false);
    }
    byok_lcd_flush();
}

static void connect_status_cb(const char *msg) {
    byok_gfx_toast("SSH CONNECT", s_pending_prof.name, msg);
}

static void vt_reply_cb(const char *data, size_t len, void *ctx) {
    (void)ctx;
    if (s_conn) ssh_client_write(s_conn, data, len);
}

static void vt_bell_cb(void *ctx) {
    (void)ctx;
    byok_led_flash(40, 28, 0, 140);
}

static void start_ssh_session(const ssh_profile_t *prof) {
    if (!byok_wifi_is_connected()) {
        byok_gfx_toast("WI-FI", "Auto-connecting Wi-Fi...", "");
        byok_ble_kb_set_wifi_priority(true);
        esp_err_t we = byok_wifi_autoconnect(9000, NULL, 0);
        byok_ble_kb_set_wifi_priority(false);
        if (we != ESP_OK) {
            byok_led_flash(45, 0, 0, 900);
            byok_gfx_toast("NO WI-FI", "Set Wi-Fi in Launcher", "or /config/wifi.json");
            vTaskDelay(pdMS_TO_TICKS(1800));
            s_scr = SCR_HOSTS;
            render_hosts();
            return;
        }
    }

    s_pending_prof = *prof;
    byok_led_set(BYOK_LED_BLINK, 0, 25, 45);
    // Keep BLE priority protected when keyboard is connected (byok_ble_kb_set_wifi_priority respects s_dev)
    byok_ble_kb_set_wifi_priority(true);

    int cols = (s_font_mode == VT_FONT_COMPACT_48X11) ? 48 : ((s_font_mode == VT_FONT_TINY_60X13) ? 60 : 40);
    int rows = (s_font_mode == VT_FONT_COMPACT_48X11) ? 11 : ((s_font_mode == VT_FONT_TINY_60X13) ? 13 : 10);
    char err[64] = "";
    s_conn = ssh_client_connect(prof, cols, rows, err, sizeof(err), connect_status_cb);
    byok_ble_kb_set_wifi_priority(false);

    if (!s_conn) {
        byok_led_flash(48, 0, 0, 1200);
        byok_led_set(BYOK_LED_BREATHE, 0, 10, 24);
        byok_gfx_toast("SSH FAILED", err[0] ? err : "Connection error", "Returning to host list...");
        vTaskDelay(pdMS_TO_TICKS(2200));
        s_scr = SCR_HOSTS;
        render_hosts();
        return;
    }

    byok_led_set(BYOK_LED_SOLID, 0, 28, 8);
    vt100_deinit(&s_vt);
    vt100_init(&s_vt, s_font_mode, vt_reply_cb, vt_bell_cb, NULL);
    s_scr = SCR_TERMINAL;
    vt100_render(&s_vt);
}

static void send_key_to_ssh(const byok_key_t *k) {
    if (!s_conn) return;
    vt100_snap_live(&s_vt);

    // Ctrl+Alt+Q -> instant Return to Launcher!
    if (k->ctrl && k->alt && k->kind == BYOK_KEY_CHAR && k->ch == 0x11) {
        ssh_client_close(s_conn);
        s_conn = NULL;
        byok_return_to_launcher();
        return;
    }

    // Ctrl+] -> cycle font size 34x6 Bold -> 40x10 Std -> 60x13 Tiny!
    if (k->ctrl && k->kind == BYOK_KEY_CHAR && k->ch == 0x1D) {
        s_font_mode = (vt_font_mode_t)((s_font_mode + 1) % 3);
        vt100_set_mode(&s_vt, s_font_mode);
        ssh_client_resize(s_conn, s_vt.cols, s_vt.rows);
        vt100_render(&s_vt);
        return;
    }

    char seq[8];
    size_t len = 0;

    if (k->alt && k->kind == BYOK_KEY_CHAR) {
        seq[len++] = 0x1B;
        seq[len++] = k->ch;
    } else {
        switch (k->kind) {
            case BYOK_KEY_CHAR:  seq[len++] = k->ch; break;
            case BYOK_KEY_ENTER: seq[len++] = '\r'; break;
            case BYOK_KEY_BKSP:  seq[len++] = 0x7F; break;
            case BYOK_KEY_TAB:   seq[len++] = '\t'; break;
            case BYOK_KEY_ESC:   seq[len++] = 0x1B; break;
            case BYOK_KEY_UP:    memcpy(seq, "\x1b[A", 3); len = 3; break;
            case BYOK_KEY_DOWN:  memcpy(seq, "\x1b[B", 3); len = 3; break;
            case BYOK_KEY_RIGHT: memcpy(seq, "\x1b[C", 3); len = 3; break;
            case BYOK_KEY_LEFT:  memcpy(seq, "\x1b[D", 3); len = 3; break;
            case BYOK_KEY_HOME:  memcpy(seq, "\x1b[H", 3); len = 3; break;
            case BYOK_KEY_END:   memcpy(seq, "\x1b[F", 3); len = 3; break;
            case BYOK_KEY_DEL:   memcpy(seq, "\x1b[3~", 4); len = 4; break;
            case BYOK_KEY_PGUP:  memcpy(seq, "\x1b[5~", 4); len = 4; break;
            case BYOK_KEY_PGDN:  memcpy(seq, "\x1b[6~", 4); len = 4; break;
            case BYOK_KEY_INS:   memcpy(seq, "\x1b[2~", 4); len = 4; break;
            case BYOK_KEY_F1:    memcpy(seq, "\x1bOP", 3); len = 3; break;
            case BYOK_KEY_F2:    memcpy(seq, "\x1bOQ", 3); len = 3; break;
            case BYOK_KEY_F3:    memcpy(seq, "\x1bOR", 3); len = 3; break;
            case BYOK_KEY_F4:    memcpy(seq, "\x1bOS", 3); len = 3; break;
            default: break;
        }
    }

    if (len > 0) {
        ssh_client_write(s_conn, seq, len);
    }
}

static void parse_quick_target(const char *s, ssh_profile_t *out) {
    memset(out, 0, sizeof(*out));
    out->port = 22;
    snprintf(out->user, sizeof(out->user), "root");
    const char *at = strchr(s, '@');
    const char *host_start = s;
    if (at) {
        size_t ul = (size_t)(at - s);
        if (ul >= sizeof(out->user)) ul = sizeof(out->user) - 1;
        memcpy(out->user, s, ul);
        out->user[ul] = 0;
        host_start = at + 1;
    }
    const char *colon = strchr(host_start, ':');
    if (colon) {
        size_t hl = (size_t)(colon - host_start);
        if (hl >= sizeof(out->host)) hl = sizeof(out->host) - 1;
        memcpy(out->host, host_start, hl);
        out->host[hl] = 0;
        int p = atoi(colon + 1);
        if (p > 0 && p <= 65535) out->port = p;
    } else {
        snprintf(out->host, sizeof(out->host), "%s", host_start);
    }
    snprintf(out->name, sizeof(out->name), "%.16s@%.20s", out->user, out->host);
}

static void open_prompt(prompt_kind_t kind, const char *title, const char *hint, bool mask) {
    s_prompt_kind = kind;
    snprintf(s_prompt_title, sizeof(s_prompt_title), "%s", title);
    snprintf(s_prompt_hint, sizeof(s_prompt_hint), "%s", hint);
    s_prompt_buf[0] = 0;
    s_prompt_len = 0;
    s_prompt_mask = mask;
    s_scr = SCR_PROMPT;
    render_prompt();
}

static void submit_prompt(void) {
    if (s_prompt_kind == PROMPT_QUICK_TARGET) {
        if (!s_prompt_buf[0]) {
            s_scr = SCR_HOSTS;
            render_hosts();
            return;
        }
        parse_quick_target(s_prompt_buf, &s_pending_prof);
        open_prompt(PROMPT_PASSWORD, "SSH PASSWORD", s_pending_prof.name, true);
    } else if (s_prompt_kind == PROMPT_PASSWORD) {
        snprintf(s_pending_prof.password, sizeof(s_pending_prof.password), "%.63s", s_prompt_buf);
        start_ssh_session(&s_pending_prof);
    }
}

static void exec_host_item(void) {
    if (s_sel < s_host_count) {
        s_pending_prof = s_hosts[s_sel];
        if (!s_pending_prof.password[0] && !s_pending_prof.key_path[0]) {
            open_prompt(PROMPT_PASSWORD, "SSH PASSWORD", s_pending_prof.name, true);
        } else {
            start_ssh_session(&s_pending_prof);
        }
    } else if (s_sel == s_host_count) {
        open_prompt(PROMPT_QUICK_TARGET, "QUICK CONNECT", "Enter user@host or user@host:port", false);
    } else if (s_sel == s_host_count + 1) {
        byok_gfx_toast("WI-FI", "Connecting saved Wi-Fi...", "");
        byok_ble_kb_set_wifi_priority(true);
        esp_err_t e = byok_wifi_autoconnect(9000, NULL, 0);
        byok_ble_kb_set_wifi_priority(false);
        char ip[24] = "Failed";
        if (e == ESP_OK) byok_wifi_get_ip(ip, sizeof(ip));
        byok_gfx_toast("WI-FI STATUS", ip, "");
        vTaskDelay(pdMS_TO_TICKS(1200));
        render_hosts();
    } else {
        byok_return_to_launcher();
    }
}

static void exec_overlay_item(void) {
    switch (s_ov_sel) {
        case 0: ssh_client_write(s_conn, "\x03", 1); s_scr = SCR_TERMINAL; break;
        case 1: ssh_client_write(s_conn, "\x1b", 1); s_scr = SCR_TERMINAL; break;
        case 2: ssh_client_write(s_conn, "\t", 1);   s_scr = SCR_TERMINAL; break;
        case 3: ssh_client_write(s_conn, "\x04", 1); s_scr = SCR_TERMINAL; break;
        case 4: ssh_client_write(s_conn, "ls -la\r", 7); s_scr = SCR_TERMINAL; break;
        case 5: ssh_client_write(s_conn, "uname -a; uptime\r", 17); s_scr = SCR_TERMINAL; break;
        case 6:
            s_font_mode = (vt_font_mode_t)((s_font_mode + 1) % 3);
            vt100_set_mode(&s_vt, s_font_mode);
            ssh_client_resize(s_conn, s_vt.cols, s_vt.rows);
            s_scr = SCR_TERMINAL;
            break;
        case 7:
            ssh_client_close(s_conn);
            s_conn = NULL;
            byok_led_set(BYOK_LED_BREATHE, 0, 10, 24);
            s_scr = SCR_HOSTS;
            render_hosts();
            return;
        case 8:
            ssh_client_close(s_conn);
            s_conn = NULL;
            byok_return_to_launcher();
            return;
    }
    vt100_render(&s_vt);
}

void app_main(void) {
    byok_power_latch_on();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 60;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    byok_backlight_set(bl);

    byok_led_init();
    byok_led_set(BYOK_LED_BREATHE, 0, 10, 24);
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_buttons_init();

    byok_gfx_toast("TomatOS SSH", "Starting terminal...", "Connecting Wi-Fi & BLE...");
    byok_sd_mount();
    load_hosts_json();
    ssh_client_global_init();

    // Initialize BLE controller FIRST (idle) if enabled so Wi-Fi starts with software coexist=1!
    s_key_q = xQueueCreate(64, sizeof(byok_key_t));
    byok_usb_serial_input_start(s_key_q);
    bool bt_en = byok_settings_load_bt_enabled();
    bool ble_ok = bt_en && (byok_ble_kb_init(s_key_q) == ESP_OK);

    // Connect Wi-Fi FIRST while BLE is idle so association never collides with BLE handshake!
    if (byok_settings_load_wifi_enabled()) {
        byok_wifi_autoconnect(7000, NULL, 0);
    }

    // Now auto-reconnect bonded BLE keyboard under active coexist=1
    if (ble_ok) {
        byok_ble_kb_autoreconnect();
    }

    render_hosts();

    uint8_t rx_buf[512];
    int64_t last_ka_ms = esp_timer_get_time() / 1000LL;
    int64_t last_render_ms = last_ka_ms;

    for (;;) {
        // 1. Drain SSH incoming data
        if (s_scr == SCR_TERMINAL && s_conn) {
            int total_read = 0;
            for (int iter = 0; iter < 8; iter++) {
                int n = ssh_client_read(s_conn, rx_buf, sizeof(rx_buf));
                if (n > 0) {
                    vt100_feed(&s_vt, rx_buf, (size_t)n);
                    total_read += n;
                } else {
                    break;
                }
            }
            if (ssh_client_is_eof(s_conn)) {
                ssh_client_close(s_conn);
                s_conn = NULL;
                byok_led_set(BYOK_LED_BREATHE, 0, 10, 24);
                byok_gfx_toast("SSH CLOSED", "Remote host disconnected", "Back to host list...");
                vTaskDelay(pdMS_TO_TICKS(1400));
                s_scr = SCR_HOSTS;
                render_hosts();
                continue;
            }
            int64_t now = esp_timer_get_time() / 1000LL;
            if (s_vt.dirty && (total_read == 0 || (now - last_render_ms) >= 45)) {
                vt100_render(&s_vt);
                last_render_ms = now;
            }
            if ((now - last_ka_ms) >= 15000) {
                last_ka_ms = now;
                ssh_client_keepalive(s_conn);
            }
        }

        // 2. Physical buttons
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                if (s_conn) { ssh_client_close(s_conn); s_conn = NULL; }
                byok_return_to_launcher();
            }
            if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                if (s_conn) { ssh_client_close(s_conn); s_conn = NULL; }
                byok_power_off();
            }

            if (s_scr == SCR_HOSTS) {
                int total = s_host_count + 3;
                if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_sel = (s_sel + total - 1) % total;
                    render_hosts();
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_sel = (s_sel + 1) % total;
                    render_hosts();
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    exec_host_item();
                } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                    byok_backlight_cycle();
                    byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    byok_return_to_launcher();
                }
            } else if (s_scr == SCR_PROMPT) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_scr = SCR_HOSTS;
                    render_hosts();
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    submit_prompt();
                }
            } else if (s_scr == SCR_TERMINAL) {
                if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    vt100_scroll_view(&s_vt, 3);
                    vt100_render(&s_vt);
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    vt100_scroll_view(&s_vt, -3);
                    vt100_render(&s_vt);
                } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_font_mode = (vt_font_mode_t)((s_font_mode + 1) % 3);
                    vt100_set_mode(&s_vt, s_font_mode);
                    if (s_conn) ssh_client_resize(s_conn, s_vt.cols, s_vt.rows);
                    vt100_render(&s_vt);
                } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_LONG) {
                    byok_backlight_cycle();
                    byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_ov_sel = 0;
                    s_scr = SCR_OVERLAY;
                    render_overlay();
                } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    // Quick snap back to live view or open overlay
                    if (s_vt.view_offset > 0) {
                        vt100_snap_live(&s_vt);
                        vt100_render(&s_vt);
                    } else {
                        s_ov_sel = 0;
                        s_scr = SCR_OVERLAY;
                        render_overlay();
                    }
                }
            } else if (s_scr == SCR_OVERLAY) {
                if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_ov_sel = (s_ov_sel + OV_COUNT - 1) % OV_COUNT;
                    render_overlay();
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_ov_sel = (s_ov_sel + 1) % OV_COUNT;
                    render_overlay();
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    exec_overlay_item();
                } else if ((bev.id == BYOK_BTN_POWER || bev.id == BYOK_BTN_LIGHT) && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_scr = SCR_TERMINAL;
                    vt100_render(&s_vt);
                }
            }
        }

        // 3. BLE Keyboard + USB Serial keyboard input
        byok_key_t kev;
        while (xQueueReceive(s_key_q, &kev, 0) == pdTRUE) {
            if (kev.kind == BYOK_KEY_EVT_BT_CONNECTED) {
                byok_led_flash(0, 40, 20, 450);
                if (s_scr == SCR_HOSTS) render_hosts();
                else if (s_scr == SCR_PROMPT) render_prompt();
                continue;
            }
            if (kev.kind == BYOK_KEY_EVT_BT_DISCONNECTED) {
                byok_led_flash(40, 18, 0, 450);
                if (s_scr == SCR_HOSTS) render_hosts();
                else if (s_scr == SCR_PROMPT) render_prompt();
                continue;
            }

            if (s_scr == SCR_TERMINAL) {
                send_key_to_ssh(&kev);
            } else if (s_scr == SCR_OVERLAY) {
                if (kev.kind == BYOK_KEY_ESC) { s_scr = SCR_TERMINAL; vt100_render(&s_vt); }
                else if (kev.kind == BYOK_KEY_UP) { s_ov_sel = (s_ov_sel + OV_COUNT - 1) % OV_COUNT; render_overlay(); }
                else if (kev.kind == BYOK_KEY_DOWN) { s_ov_sel = (s_ov_sel + 1) % OV_COUNT; render_overlay(); }
                else if (kev.kind == BYOK_KEY_ENTER) { exec_overlay_item(); }
            } else if (s_scr == SCR_PROMPT) {
                if (kev.kind == BYOK_KEY_ENTER) {
                    submit_prompt();
                } else if (kev.kind == BYOK_KEY_ESC) {
                    s_scr = SCR_HOSTS;
                    render_hosts();
                } else if (kev.kind == BYOK_KEY_BKSP) {
                    if (s_prompt_len > 0) {
                        s_prompt_buf[--s_prompt_len] = 0;
                        render_prompt();
                    }
                } else if (kev.kind == BYOK_KEY_CHAR && !kev.ctrl && kev.ch >= 32 && kev.ch <= 126 && s_prompt_len < 90) {
                    s_prompt_buf[s_prompt_len++] = kev.ch;
                    s_prompt_buf[s_prompt_len] = 0;
                    render_prompt();
                }
            } else if (s_scr == SCR_HOSTS) {
                int total = s_host_count + 3;
                if (kev.kind == BYOK_KEY_UP) { s_sel = (s_sel + total - 1) % total; render_hosts(); }
                else if (kev.kind == BYOK_KEY_DOWN) { s_sel = (s_sel + 1) % total; render_hosts(); }
                else if (kev.kind == BYOK_KEY_ENTER) { exec_host_item(); }
                else if (kev.kind == BYOK_KEY_ESC) { byok_return_to_launcher(); }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(12));
    }
}
