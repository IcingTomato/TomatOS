// TomatOS Paper Portable SSH-2 Terminal (01_SSH_Terminal.bin)
// Auto-switches PaperMono-Lite to Landscape 800x480 for a real 80x27 / 100x34 / 57x18 Linux workstation shell!
// Supports BLE HID & USB-Serial keyboards, touch host picker, touch soft-keys (CTRL+C/ESC/TAB/FONT/MENU/FULL REF),
// and saved hosts from /sdcard/config/ssh_hosts.json + Quick Connect user@host.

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
    PROMPT_QUICK_TARGET = 0,
    PROMPT_PASSWORD,
} prompt_kind_t;

static QueueHandle_t  s_key_q = NULL;
static ssh_profile_t  s_hosts[MAX_HOSTS];
static int            s_host_count = 0;

static ssh_screen_t   s_scr = SCR_HOSTS;
static int            s_sel = 0;
static int            s_scroll = 0;

static prompt_kind_t  s_prompt_kind = PROMPT_QUICK_TARGET;
static char           s_prompt_title[32] = "";
static char           s_prompt_hint[64] = "";
static char           s_prompt_buf[96] = "";
static int            s_prompt_len = 0;
static bool           s_prompt_mask = false;
static ssh_profile_t  s_pending_prof;

static vt100_t        s_vt;
static ssh_conn_t    *s_conn = NULL;
static vt_font_mode_t s_font_mode = VT_FONT_COMPACT_48X11; // 80x27 default
static int            s_ov_sel = 0;

static const char *OV_ITEMS[] = {
    "Send Ctrl+C  (^C)",
    "Send Esc     (ESC)",
    "Send Tab     (TAB)",
    "Send Ctrl+D  (^D)",
    "Macro: ls -la",
    "Macro: uname -a; uptime",
    "Cycle Font (80x27 / 100x34 / 57x18)",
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
    if (sz <= 0 || sz > 16384) { fclose(f); return; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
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
    int sw = BYOK_LCD_W;
    byok_gfx_fill_rect(0, 0, sw, 46, false);
    byok_gfx_str_ui_s_max(20, 14, title, sw - 200, 2, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12,
                                  byok_wifi_is_connected(),
                                  byok_ble_kb_is_connected(),
                                  byok_power_battery_pct(),
                                  byok_power_charge_state() == BYOK_CHG_CHARGING);
    byok_gfx_hline(20, 44, sw - 40, true);
}

static void render_hosts(void) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    byok_gfx_clear(true);
    draw_topbar("TOMATOS SSH TERMINAL (800X480 LANDSCAPE)");

    int total = s_host_count + 3;
    const int vis = 6, rh = 58, y0 = 56;
    if (s_sel >= total) s_sel = total - 1;
    if (s_sel < 0) s_sel = 0;
    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + vis) s_scroll = s_sel - vis + 1;

    for (int row = 0; row < vis; row++) {
        int idx = s_scroll + row;
        if (idx >= total) break;
        int y = y0 + row * rh;
        bool sel = (idx == s_sel);
        if (sel) byok_gfx_fill_rect(16, y + 6, 6, rh - 14, true);

        char title[64], sub[72] = "";
        if (idx < s_host_count) {
            snprintf(title, sizeof(title), "%.38s", s_hosts[idx].name);
            snprintf(sub, sizeof(sub), "%.20s@%.28s:%d", s_hosts[idx].user, s_hosts[idx].host, s_hosts[idx].port);
        } else if (idx == s_host_count) {
            snprintf(title, sizeof(title), "Quick Connect (user@host)");
            snprintf(sub, sizeof(sub), "Type address on BLE or USB-Serial keyboard");
        } else if (idx == s_host_count + 1) {
            char ip[24] = "offline";
            byok_wifi_get_ip(ip, sizeof(ip));
            snprintf(title, sizeof(title), "Wi-Fi Reconnect");
            snprintf(sub, sizeof(sub), "Current IP: %s", ip);
        } else {
            snprintf(title, sizeof(title), "Return to TomatOS Launcher");
            snprintf(sub, sizeof(sub), "Exit SSH terminal");
        }
        byok_gfx_str7x12_s_max(32, y + 6, title, sw - 40, 2, false);
        byok_gfx_str_ui_s_max(32, y + 34, sub, sw - 40, 2, false);
        for (int px = 24; px < sw - 24; px += 4) byok_gfx_pixel(px, y + rh - 1, true);
    }

    byok_gfx_hline(0, sh - 46, sw, true);
    byok_gfx_str_ui_s(24, sh - 28, "TAP ANY HOST TO CONNECT   |   KEY1+KEY2: TOMATOS", 2, false);
    byok_lcd_flush();
}

static void render_prompt(void) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    byok_gfx_clear(true);
    draw_topbar(s_prompt_title);
    byok_gfx_str_ui_s_max(28, 72, s_prompt_hint, sw - 40, 2, false);

    byok_gfx_round_rect(28, 114, sw - 56, 62, 8, true);
    char disp[96];
    if (s_prompt_mask) {
        int n = s_prompt_len < 95 ? s_prompt_len : 95;
        memset(disp, '*', (size_t)n);
        disp[n] = 0;
    } else {
        snprintf(disp, sizeof(disp), "%s", s_prompt_buf);
    }
    int start = (s_prompt_len > 48) ? (s_prompt_len - 48) : 0;
    byok_gfx_str7x12_s_max(42, 134, disp + start, sw - 56, 2, false);

    byok_gfx_str_ui_s(28, 210, "TYPE VIA BLE HID KEYBOARD OR USB SERIAL CONSOLE", 2, false);
    byok_gfx_round_rect(28, sh - 108, 200, 62, 6, true);
    byok_gfx_str_ui_s(84, sh - 82, "CANCEL", 2, false);
    byok_gfx_fill_round_rect(sw - 228, sh - 108, 200, 62, 6, true);
    byok_gfx_str_ui_s(sw - 170, sh - 82, "CONNECT", 2, true);
    byok_lcd_flush();
}

static void render_overlay(void) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int mw = 520, rh = 42, mh = OV_COUNT * rh + 36;
    int mx = (sw - mw) / 2, my = (sh - mh) / 2;
    byok_gfx_fill_rect(mx, my, mw, mh, false);
    byok_gfx_round_rect(mx, my, mw, mh, 8, true);
    byok_gfx_round_rect(mx + 2, my + 2, mw - 4, mh - 4, 7, true);
    for (int i = 0; i < OV_COUNT; i++) {
        int y = my + 18 + i * rh;
        bool sel = (i == s_ov_sel);
        if (sel) byok_gfx_fill_round_rect(mx + 14, y + 4, mw - 28, rh - 8, 4, true);
        byok_gfx_str_ui_s_max(mx + 26, y + 14, OV_ITEMS[i], mx + mw - 20, 2, sel);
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
    byok_led_flash(40, 28, 0, 120);
}

static void start_ssh_session(const ssh_profile_t *prof) {
    if (!byok_wifi_is_connected()) {
        byok_gfx_toast("WI-FI", "Auto-connecting Wi-Fi...", "");
        byok_ble_kb_set_wifi_priority(true);
        esp_err_t we = byok_wifi_autoconnect(9000, NULL, 0);
        byok_ble_kb_set_wifi_priority(false);
        if (we != ESP_OK) {
            byok_gfx_toast("NO WI-FI", "Set Wi-Fi in TomatOS System", "");
            vTaskDelay(pdMS_TO_TICKS(1600));
            s_scr = SCR_HOSTS;
            render_hosts();
            return;
        }
    }

    s_pending_prof = *prof;
    byok_ble_kb_set_wifi_priority(true);
    int cols = (s_font_mode == VT_FONT_COMPACT_48X11) ? 80 : ((s_font_mode == VT_FONT_TINY_60X13) ? 100 : 57);
    int rows = (s_font_mode == VT_FONT_COMPACT_48X11) ? 27 : ((s_font_mode == VT_FONT_TINY_60X13) ? 34 : 18);
    char err[64] = "";
    s_conn = ssh_client_connect(prof, cols, rows, err, sizeof(err), connect_status_cb);
    byok_ble_kb_set_wifi_priority(false);

    if (!s_conn) {
        byok_gfx_toast("SSH FAILED", err[0] ? err : "Connection error", "");
        vTaskDelay(pdMS_TO_TICKS(1800));
        s_scr = SCR_HOSTS;
        render_hosts();
        return;
    }

    vt100_deinit(&s_vt);
    vt100_init(&s_vt, s_font_mode, vt_reply_cb, vt_bell_cb, NULL);
    s_scr = SCR_TERMINAL;
    vt100_render(&s_vt);
}

static void send_key_to_ssh(const byok_key_t *k) {
    if (!s_conn) return;
    vt100_snap_live(&s_vt);
    if (k->ctrl && k->alt && k->kind == BYOK_KEY_CHAR && k->ch == 0x11) {
        ssh_client_close(s_conn); s_conn = NULL; byok_return_to_launcher(); return;
    }
    if (k->ctrl && k->kind == BYOK_KEY_CHAR && k->ch == 0x1D) {
        s_font_mode = (vt_font_mode_t)((s_font_mode + 1) % 3);
        vt100_set_mode(&s_vt, s_font_mode);
        ssh_client_resize(s_conn, s_vt.cols, s_vt.rows);
        vt100_render(&s_vt);
        return;
    }
    char seq[8]; size_t len = 0;
    if (k->alt && k->kind == BYOK_KEY_CHAR) { seq[len++] = 0x1B; seq[len++] = k->ch; }
    else {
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
            default: break;
        }
    }
    if (len > 0) ssh_client_write(s_conn, seq, len);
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
        memcpy(out->user, s, ul); out->user[ul] = 0;
        host_start = at + 1;
    }
    const char *colon = strchr(host_start, ':');
    if (colon) {
        size_t hl = (size_t)(colon - host_start);
        if (hl >= sizeof(out->host)) hl = sizeof(out->host) - 1;
        memcpy(out->host, host_start, hl); out->host[hl] = 0;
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
    s_prompt_buf[0] = 0; s_prompt_len = 0; s_prompt_mask = mask;
    s_scr = SCR_PROMPT;
    render_prompt();
}

static void submit_prompt(void) {
    if (s_prompt_kind == PROMPT_QUICK_TARGET) {
        if (!s_prompt_buf[0]) { s_scr = SCR_HOSTS; render_hosts(); return; }
        parse_quick_target(s_prompt_buf, &s_pending_prof);
        open_prompt(PROMPT_PASSWORD, "SSH PASSWORD", s_pending_prof.name, true);
    } else {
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
        vTaskDelay(pdMS_TO_TICKS(1000));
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
            ssh_client_close(s_conn); s_conn = NULL;
            s_scr = SCR_HOSTS; render_hosts(); return;
        case 8:
            ssh_client_close(s_conn); s_conn = NULL;
            byok_return_to_launcher(); return;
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

    int bl = 20; uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(byok_settings_load_dark_mode());
    m5p_lcd_set_landscape(true); // 800x480 full landscape workstation terminal!
    byok_buttons_init();
    m5p_touch_init();

    byok_gfx_toast("TOMATOS SSH", "Connecting Wi-Fi & BLE KB...", "Landscape 800x480");
    byok_sd_mount();
    load_hosts_json();
    ssh_client_global_init();

    s_key_q = xQueueCreate(64, sizeof(byok_key_t));
    byok_usb_serial_input_start(s_key_q);
    bool bt_en = byok_settings_load_bt_enabled();
    bool ble_ok = bt_en && (byok_ble_kb_init(s_key_q) == ESP_OK);
    if (byok_settings_load_wifi_enabled()) byok_wifi_autoconnect(7000, NULL, 0);
    if (ble_ok) byok_ble_kb_autoreconnect();

    render_hosts();

    uint8_t rx_buf[512];
    int64_t last_ka_ms = esp_timer_get_time() / 1000LL;
    int64_t last_render_ms = last_ka_ms;

    for (;;) {
        if (s_scr == SCR_TERMINAL && s_conn) {
            int total_read = 0;
            for (int iter = 0; iter < 12; iter++) {
                int n = ssh_client_read(s_conn, rx_buf, sizeof(rx_buf));
                if (n > 0) { vt100_feed(&s_vt, rx_buf, (size_t)n); total_read += n; }
                else break;
            }
            if (ssh_client_is_eof(s_conn)) {
                ssh_client_close(s_conn); s_conn = NULL;
                byok_gfx_toast("SSH CLOSED", "Remote host disconnected", "");
                vTaskDelay(pdMS_TO_TICKS(1200));
                s_scr = SCR_HOSTS;
                render_hosts();
                continue;
            }
            int64_t now = esp_timer_get_time() / 1000LL;
            // Batch rapid terminal output (~220ms coalescing) for crisp fast E-Ink updates
            if (s_vt.dirty && (total_read == 0 || (now - last_render_ms) >= 220)) {
                vt100_render(&s_vt);
                last_render_ms = now;
            }
            if ((now - last_ka_ms) >= 15000) { last_ka_ms = now; ssh_client_keepalive(s_conn); }
        }

        // Touch events
        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
            if (s_scr == SCR_HOSTS && tev.kind == M5P_TOUCH_TAP) {
                if (tev.y >= 56 && tev.y < 56 + 6 * 58) {
                    int idx = s_scroll + (tev.y - 56) / 58;
                    if (idx >= 0 && idx < s_host_count + 3) { s_sel = idx; exec_host_item(); }
                }
            } else if (s_scr == SCR_PROMPT && tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 110) {
                if (tev.x < sw / 2) { s_scr = SCR_HOSTS; render_hosts(); }
                else submit_prompt();
            } else if (s_scr == SCR_TERMINAL) {
                if (tev.kind == M5P_TOUCH_SWIPE_DOWN) { vt100_scroll_view(&s_vt, 8); vt100_render(&s_vt); }
                else if (tev.kind == M5P_TOUCH_SWIPE_UP) { vt100_scroll_view(&s_vt, -8); vt100_render(&s_vt); }
                else if (tev.kind == M5P_TOUCH_TAP && tev.y >= sh - 40) {
                    int slot = (tev.x * 6) / sw;
                    if (slot == 0) ssh_client_write(s_conn, "\x03", 1);
                    else if (slot == 1) ssh_client_write(s_conn, "\x1b", 1);
                    else if (slot == 2) ssh_client_write(s_conn, "\t", 1);
                    else if (slot == 3) {
                        s_font_mode = (vt_font_mode_t)((s_font_mode + 1) % 3);
                        vt100_set_mode(&s_vt, s_font_mode);
                        if (s_conn) ssh_client_resize(s_conn, s_vt.cols, s_vt.rows);
                        vt100_render(&s_vt);
                    } else if (slot == 4) { s_ov_sel = 0; s_scr = SCR_OVERLAY; render_overlay(); }
                    else { m5p_lcd_flush_full(); }
                }
            } else if (s_scr == SCR_OVERLAY && tev.kind == M5P_TOUCH_TAP) {
                int mw = 520, rh = 42, mh = OV_COUNT * rh + 36;
                int mx = (sw - mw) / 2, my = (sh - mh) / 2;
                if (tev.x >= mx && tev.x <= mx + mw && tev.y >= my + 18 && tev.y < my + 18 + OV_COUNT * rh) {
                    s_ov_sel = (tev.y - (my + 18)) / rh;
                    exec_overlay_item();
                } else {
                    s_scr = SCR_TERMINAL;
                    vt100_render(&s_vt);
                }
            }
        }

        // Physical buttons
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                if (s_conn) { ssh_client_close(s_conn); s_conn = NULL; }
                byok_return_to_launcher();
            }
            if (s_scr == SCR_HOSTS) {
                int total = s_host_count + 3;
                if (bev.id == BYOK_BTN_UP) { s_sel = (s_sel + total - 1) % total; render_hosts(); }
                else if (bev.id == BYOK_BTN_DOWN) { s_sel = (s_sel + 1) % total; render_hosts(); }
                else if (bev.id == BYOK_BTN_EXECUTE) exec_host_item();
                else if (bev.id == BYOK_BTN_POWER) byok_return_to_launcher();
            } else if (s_scr == SCR_PROMPT) {
                if (bev.id == BYOK_BTN_POWER) { s_scr = SCR_HOSTS; render_hosts(); }
                else if (bev.id == BYOK_BTN_EXECUTE) submit_prompt();
            } else if (s_scr == SCR_TERMINAL) {
                if (bev.id == BYOK_BTN_UP) { vt100_scroll_view(&s_vt, 5); vt100_render(&s_vt); }
                else if (bev.id == BYOK_BTN_DOWN) { vt100_scroll_view(&s_vt, -5); vt100_render(&s_vt); }
                else if (bev.id == BYOK_BTN_EXECUTE || bev.id == BYOK_BTN_POWER) { s_ov_sel = 0; s_scr = SCR_OVERLAY; render_overlay(); }
            } else if (s_scr == SCR_OVERLAY) {
                if (bev.id == BYOK_BTN_UP) { s_ov_sel = (s_ov_sel + OV_COUNT - 1) % OV_COUNT; render_overlay(); }
                else if (bev.id == BYOK_BTN_DOWN) { s_ov_sel = (s_ov_sel + 1) % OV_COUNT; render_overlay(); }
                else if (bev.id == BYOK_BTN_EXECUTE) exec_overlay_item();
                else if (bev.id == BYOK_BTN_POWER) { s_scr = SCR_TERMINAL; vt100_render(&s_vt); }
            }
        }

        // BLE Keyboard + USB Serial input
        byok_key_t kev;
        while (xQueueReceive(s_key_q, &kev, 0) == pdTRUE) {
            if (kev.kind == BYOK_KEY_EVT_BT_CONNECTED || kev.kind == BYOK_KEY_EVT_BT_DISCONNECTED) {
                if (s_scr == SCR_HOSTS) render_hosts();
                else if (s_scr == SCR_PROMPT) render_prompt();
                continue;
            }
            if (s_scr == SCR_TERMINAL) send_key_to_ssh(&kev);
            else if (s_scr == SCR_OVERLAY) {
                if (kev.kind == BYOK_KEY_ESC) { s_scr = SCR_TERMINAL; vt100_render(&s_vt); }
                else if (kev.kind == BYOK_KEY_UP) { s_ov_sel = (s_ov_sel + OV_COUNT - 1) % OV_COUNT; render_overlay(); }
                else if (kev.kind == BYOK_KEY_DOWN) { s_ov_sel = (s_ov_sel + 1) % OV_COUNT; render_overlay(); }
                else if (kev.kind == BYOK_KEY_ENTER) exec_overlay_item();
            } else if (s_scr == SCR_PROMPT) {
                if (kev.kind == BYOK_KEY_ENTER) submit_prompt();
                else if (kev.kind == BYOK_KEY_ESC) { s_scr = SCR_HOSTS; render_hosts(); }
                else if (kev.kind == BYOK_KEY_BKSP) { if (s_prompt_len > 0) { s_prompt_buf[--s_prompt_len] = 0; render_prompt(); } }
                else if (kev.kind == BYOK_KEY_CHAR && !kev.ctrl && kev.ch >= 32 && kev.ch <= 126 && s_prompt_len < 90) {
                    s_prompt_buf[s_prompt_len++] = kev.ch; s_prompt_buf[s_prompt_len] = 0; render_prompt();
                }
            } else if (s_scr == SCR_HOSTS) {
                int total = s_host_count + 3;
                if (kev.kind == BYOK_KEY_UP) { s_sel = (s_sel + total - 1) % total; render_hosts(); }
                else if (kev.kind == BYOK_KEY_DOWN) { s_sel = (s_sel + 1) % total; render_hosts(); }
                else if (kev.kind == BYOK_KEY_ENTER) exec_host_item();
                else if (kev.kind == BYOK_KEY_ESC) byok_return_to_launcher();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}
