// TomatOS Paper Edition On-Device SD File Manager + 46x38 Text Editor + Wireless Web/WebDAV UI
// Designed for 480x800 220-PPI E-Ink: touch-first rows, swipe paging, on-screen QWERTY keyboard,
// and crisp zero-flicker refreshes.

#include "file_mgr.h"
#include "metro_ui.h"
#include "touch_kbd.h"
#include "web_files.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define FM_MAX_ENTRIES  128
#define FM_LIST_Y0      104
#define FM_ROW_H        62
#define FM_VIS_ROWS     10

#define ED_MAX_BYTES    131072
#define ED_COLS         46
#define ED_CELL_W       10
#define ED_CELL_H       16
#define ED_Y0           106
#define ED_ROWS_FULL    38
#define ED_ROWS_KBD     23

typedef enum {
    FM_BROWSE = 0,
    FM_ACTION,
    FM_DELETE_CONFIRM,
    FM_NAME_INPUT,
    FM_EDITOR,
    FM_ED_MENU,
    FM_ED_SAVE_CONFIRM,
    FM_SERVER,
} fm_mode_t;

typedef struct {
    char     name[96];
    bool     is_dir;
    bool     is_special; // 1 = Wi-Fi Share, 2 = ".."
    uint8_t  special_id;
    uint32_t size;
} fm_entry_t;

static fm_mode_t  s_mode = FM_BROWSE;
static char       s_dir[256] = BYOK_SD_MOUNT;
static fm_entry_t s_entries[FM_MAX_ENTRIES];
static int        s_count = 0;
static int        s_sel = 0;
static int        s_scroll = 0;
static int        s_act_sel = 0;

// Name input (New File / New Folder)
static bool         s_name_is_dir = false;
static char         s_name_buf[80] = "";
static int          s_name_len = 0;
static tkbd_layer_t s_kbd_layer = TKBD_LOWER;

// Editor state (PSRAM-backed)
static char      *s_ed_buf = NULL;
static size_t     s_ed_len = 0;
static size_t     s_ed_pos = 0;
static bool       s_ed_dirty = false;
static bool       s_ed_kbd = false;
static char       s_ed_path[320] = "";
static char       s_ed_name[96] = "";
static int        s_ed_top = 0;
static int        s_ed_left = 0;
static int        s_ed_menu_sel = 0;
static int64_t    s_ed_saved_until_ms = 0;

static inline int ed_vis_rows(void) {
    return s_ed_kbd ? ED_ROWS_KBD : ED_ROWS_FULL;
}

static bool is_root_dir(void) {
    return strcmp(s_dir, BYOK_SD_MOUNT) == 0;
}

static void join_path(const char *dir, const char *name, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%.190s/%.95s", dir, name);
}

static int cmp_fm(const void *a, const void *b) {
    const fm_entry_t *ea = (const fm_entry_t *)a;
    const fm_entry_t *eb = (const fm_entry_t *)b;
    if (ea->is_special != eb->is_special) return ea->is_special ? -1 : 1;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void clamp_browse_scroll(void) {
    if (s_count <= 0) { s_sel = s_scroll = 0; return; }
    if (s_sel < 0) s_sel = 0;
    if (s_sel >= s_count) s_sel = s_count - 1;
    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + FM_VIS_ROWS) s_scroll = s_sel - FM_VIS_ROWS + 1;
    int max_sc = s_count - FM_VIS_ROWS;
    if (max_sc < 0) max_sc = 0;
    if (s_scroll > max_sc) s_scroll = max_sc;
    if (s_scroll < 0) s_scroll = 0;
}

static void reload_dir(void) {
    s_count = 0;
    if (!byok_sd_is_mounted()) byok_sd_mount();
    if (!byok_sd_is_mounted()) {
        s_sel = s_scroll = 0;
        return;
    }

    if (is_root_dir()) {
        fm_entry_t *e = &s_entries[s_count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "wi-fi share (web/dav)");
        e->is_special = true;
        e->special_id = 1;
    } else {
        fm_entry_t *e = &s_entries[s_count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "..");
        e->is_dir = true;
        e->is_special = true;
        e->special_id = 2;
    }

    DIR *d = opendir(s_dir);
    if (d) {
        struct dirent *de;
        char full[360];
        while ((de = readdir(d)) != NULL && s_count < FM_MAX_ENTRIES) {
            if (de->d_name[0] == '.') continue;
            join_path(s_dir, de->d_name, full, sizeof(full));
            struct stat st = {0};
            if (stat(full, &st) != 0) continue;
            fm_entry_t *e = &s_entries[s_count++];
            memset(e, 0, sizeof(*e));
            snprintf(e->name, sizeof(e->name), "%.95s", de->d_name);
            e->is_dir = S_ISDIR(st.st_mode);
            e->size = e->is_dir ? 0 : (uint32_t)st.st_size;
        }
        closedir(d);
    }

    if (s_count > 1) {
        qsort(&s_entries[1], (size_t)(s_count - 1), sizeof(fm_entry_t), cmp_fm);
    }
    clamp_browse_scroll();
}

static bool rm_rf_local(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0;
    DIR *d = opendir(path);
    if (!d) return false;
    struct dirent *de;
    char child[384];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(child, sizeof(child), "%.240s/%.130s", path, de->d_name);
        rm_rf_local(child);
    }
    closedir(d);
    return rmdir(path) == 0;
}

static bool is_binary_ext(const char *name) {
    size_t l = strlen(name);
    if (l < 4) return false;
    const char *e = name + l - 4;
    if (strcasecmp(e, ".bin") == 0 || strcasecmp(e, ".png") == 0 ||
        strcasecmp(e, ".jpg") == 0 || strcasecmp(e, ".elf") == 0 ||
        strcasecmp(e, ".zip") == 0 || strcasecmp(e, ".pdf") == 0) return true;
    if (l >= 5) {
        const char *e5 = name + l - 5;
        if (strcasecmp(e5, ".epub") == 0 || strcasecmp(e5, ".mobi") == 0) return true;
    }
    return false;
}

static bool go_parent_dir(void) {
    if (is_root_dir()) return false;
    char *slash = strrchr(s_dir, '/');
    if (slash && slash > s_dir + strlen(BYOK_SD_MOUNT) - 1) *slash = 0;
    if (strlen(s_dir) < strlen(BYOK_SD_MOUNT)) snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
    s_sel = s_scroll = 0;
    reload_dir();
    return true;
}

// ============================================================================
// Text Editor Buffer Helpers
// ============================================================================
static void ed_free_buf(void) {
    if (s_ed_buf) {
        free(s_ed_buf);
        s_ed_buf = NULL;
    }
    s_ed_len = s_ed_pos = 0;
    s_ed_dirty = false;
    s_ed_kbd = false;
}

static bool ed_open_file(const char *path, const char *name) {
    ed_free_buf();
    s_ed_buf = heap_caps_malloc(ED_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ed_buf) s_ed_buf = malloc(16384);
    if (!s_ed_buf) return false;

    snprintf(s_ed_path, sizeof(s_ed_path), "%s", path);
    snprintf(s_ed_name, sizeof(s_ed_name), "%s", name);
    s_ed_len = 0;
    s_ed_pos = 0;
    s_ed_top = 0;
    s_ed_left = 0;
    s_ed_dirty = false;
    s_ed_kbd = false;
    s_ed_saved_until_ms = 0;

    FILE *f = fopen(path, "rb");
    if (f) {
        char tmp[512];
        size_t rd;
        while ((rd = fread(tmp, 1, sizeof(tmp), f)) > 0 && s_ed_len + 1 < ED_MAX_BYTES) {
            for (size_t i = 0; i < rd && s_ed_len + 1 < ED_MAX_BYTES; i++) {
                char c = tmp[i];
                if (c == '\r') continue;
                if (c == '\t') {
                    for (int k = 0; k < 2 && s_ed_len + 1 < ED_MAX_BYTES; k++) s_ed_buf[s_ed_len++] = ' ';
                } else if (c == '\n' || (c >= 32 && c <= 126)) {
                    s_ed_buf[s_ed_len++] = c;
                } else {
                    s_ed_buf[s_ed_len++] = '.';
                }
            }
        }
        fclose(f);
    }
    s_ed_buf[s_ed_len] = 0;
    s_mode = FM_EDITOR;
    return true;
}

static bool ed_save_file(void) {
    if (!s_ed_buf || !s_ed_path[0]) return false;
    FILE *f = fopen(s_ed_path, "wb");
    if (!f) return false;
    bool ok = (s_ed_len == 0 || fwrite(s_ed_buf, 1, s_ed_len, f) == s_ed_len);
    fclose(f);
    if (ok) {
        s_ed_dirty = false;
        s_ed_saved_until_ms = (esp_timer_get_time() / 1000LL) + 2000;
        byok_led_flash(0, 40, 0, 350);
    } else {
        byok_led_flash(45, 0, 0, 500);
    }
    return ok;
}

static void ed_pos_to_lc(size_t pos, int *out_line, int *out_col) {
    int line = 0, col = 0;
    if (pos > s_ed_len) pos = s_ed_len;
    for (size_t i = 0; i < pos; i++) {
        if (s_ed_buf[i] == '\n') { line++; col = 0; }
        else col++;
    }
    if (out_line) *out_line = line;
    if (out_col) *out_col = col;
}

static size_t ed_lc_to_pos(int target_line, int target_col) {
    if (target_line < 0) target_line = 0;
    if (target_col < 0) target_col = 0;
    int line = 0;
    size_t i = 0;
    while (i < s_ed_len && line < target_line) {
        if (s_ed_buf[i++] == '\n') line++;
    }
    int col = 0;
    while (i < s_ed_len && s_ed_buf[i] != '\n' && col < target_col) {
        i++;
        col++;
    }
    return i;
}

static void ed_sync_viewport(void) {
    int ln = 0, col = 0;
    int vr = ed_vis_rows();
    ed_pos_to_lc(s_ed_pos, &ln, &col);
    if (ln < s_ed_top) s_ed_top = ln;
    if (ln >= s_ed_top + vr) s_ed_top = ln - vr + 1;
    if (col < s_ed_left) s_ed_left = col;
    if (col >= s_ed_left + ED_COLS) s_ed_left = col - ED_COLS + 1;
}

static void ed_insert_char(char c) {
    if (!s_ed_buf || s_ed_len + 1 >= ED_MAX_BYTES) return;
    memmove(s_ed_buf + s_ed_pos + 1, s_ed_buf + s_ed_pos, s_ed_len - s_ed_pos + 1);
    s_ed_buf[s_ed_pos++] = c;
    s_ed_len++;
    s_ed_dirty = true;
    ed_sync_viewport();
}

static void ed_backspace(void) {
    if (!s_ed_buf || s_ed_pos == 0) return;
    memmove(s_ed_buf + s_ed_pos - 1, s_ed_buf + s_ed_pos, s_ed_len - s_ed_pos + 1);
    s_ed_pos--;
    s_ed_len--;
    s_ed_dirty = true;
    ed_sync_viewport();
}

static void ed_delete_at(void) {
    if (!s_ed_buf || s_ed_pos >= s_ed_len) return;
    memmove(s_ed_buf + s_ed_pos, s_ed_buf + s_ed_pos + 1, s_ed_len - s_ed_pos);
    s_ed_len--;
    s_ed_dirty = true;
    ed_sync_viewport();
}

static void ed_move_vertical(int delta) {
    int ln = 0, col = 0;
    ed_pos_to_lc(s_ed_pos, &ln, &col);
    int nln = ln + delta;
    if (nln < 0) nln = 0;
    s_ed_pos = ed_lc_to_pos(nln, col);
    ed_sync_viewport();
}

static void open_wifi_share(void) {
    if (!byok_wifi_is_connected()) {
        if (!byok_settings_load_wifi_enabled()) {
            metro_toast("WI-FI IS OFF", "Enable Wi-Fi in System", "then open Wi-Fi Share");
            vTaskDelay(pdMS_TO_TICKS(1500));
            return;
        }
        metro_toast("WI-FI SHARE", "Connecting saved Wi-Fi...", "");
        byok_wifi_autoconnect(7000, NULL, 0);
    }
    if (byok_wifi_is_connected()) {
        web_files_start();
    }
    s_mode = FM_SERVER;
}

// ============================================================================
// Formatting & Rendering (480x800 E-Ink)
// ============================================================================
static void fmt_size(uint32_t sz, char *out, size_t len) {
    if (sz >= 1048576) snprintf(out, len, "%lu.%luM", (unsigned long)(sz / 1048576), (unsigned long)((sz % 1048576) * 10 / 1048576));
    else if (sz >= 1024) snprintf(out, len, "%luK", (unsigned long)(sz / 1024));
    else snprintf(out, len, "%luB", (unsigned long)sz);
}

static void render_browse(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    const char *rel = s_dir + strlen(BYOK_SD_MOUNT);
    char peek[40] = "/";
    if (rel[0]) snprintf(peek, sizeof(peek), "%.24s", rel);
    metro_draw_sub_header("files", peek, wifi, bt, batt_pct, charging);

    if (!byok_sd_is_mounted()) {
        metro_item_str_clip(24, 150, "no microsd card", 20, 120, BYOK_LCD_W - 20, 200, true, false);
        metro_sub_str_clip(24, 190, "insert fat32 microsd and tap refresh", 20, 180, BYOK_LCD_W - 20, 230, false);
        metro_draw_bottom_bar("BACK", "RETRY SD", "REFRESH", NULL);
        byok_lcd_flush();
        return;
    }

    clamp_browse_scroll();
    for (int r = 0; r < FM_VIS_ROWS; r++) {
        int idx = s_scroll + r;
        if (idx >= s_count) break;
        const fm_entry_t *e = &s_entries[idx];
        int y = FM_LIST_Y0 + r * FM_ROW_H;

        char disp[100], tag[16];
        if (e->is_special && e->special_id == 1) {
            snprintf(disp, sizeof(disp), "%s", e->name);
            snprintf(tag, sizeof(tag), "%s", web_files_is_running() ? "ON" : "OFF");
        } else if (e->is_special && e->special_id == 2) {
            snprintf(disp, sizeof(disp), ".. (parent folder)");
            snprintf(tag, sizeof(tag), "UP");
        } else if (e->is_dir) {
            snprintf(disp, sizeof(disp), "%.94s/", e->name);
            snprintf(tag, sizeof(tag), "DIR");
        } else {
            snprintf(disp, sizeof(disp), "%.95s", e->name);
            fmt_size(e->size, tag, sizeof(tag));
        }

        metro_draw_row(y, FM_ROW_H, disp, NULL, tag, (idx == s_sel));
    }

    metro_scrollbar(BYOK_LCD_W - 10, FM_LIST_Y0 + 4, FM_VIS_ROWS * FM_ROW_H - 8,
                    s_count, FM_VIS_ROWS, s_scroll);

    metro_draw_bottom_bar("PREV", "NEXT", "MENU", "SHARE");
    byok_lcd_flush();
}

static void render_action(bool wifi, bool bt, int batt_pct, bool charging) {
    static const char *ACTS[5] = {
        "open / edit",
        "new file",
        "new folder",
        "delete selected",
        "wi-fi share (web/dav)",
    };
    static const char *SUBS[5] = {
        "view folder or edit text file",
        "create a blank file in current folder",
        "create a subfolder on microsd",
        "permanently delete highlighted item",
        "browse & upload via browser or finder",
    };

    byok_gfx_clear(true);
    char peek[36] = "actions";
    if (s_sel < s_count && !s_entries[s_sel].is_special) {
        snprintf(peek, sizeof(peek), "%.20s", s_entries[s_sel].name);
    }
    metro_draw_sub_header("menu", peek, wifi, bt, batt_pct, charging);

    for (int i = 0; i < 5; i++) {
        metro_draw_row(112 + i * 76, 76, ACTS[i], SUBS[i], NULL, (i == s_act_sel));
    }
    metro_draw_bottom_bar("BACK", "REFRESH", NULL, NULL);
    byok_lcd_flush();
}

static void render_delete_confirm(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    metro_draw_sub_header("delete", "confirm", wifi, bt, batt_pct, charging);

    byok_gfx_round_rect(24, 150, BYOK_LCD_W - 48, 220, 8, true);
    metro_item_str_clip(44, 178, "delete permanently?", 40, 160, BYOK_LCD_W - 40, 220, true, false);
    if (s_sel < s_count) {
        metro_item_str_clip(44, 228, s_entries[s_sel].name, 40, 220, BYOK_LCD_W - 40, 270, false, false);
    }
    metro_sub_str_clip(44, 286, "this action cannot be undone.", 40, 270, BYOK_LCD_W - 40, 330, false);

    // Large direct touch confirmation buttons
    byok_gfx_round_rect(24, 410, 206, 72, 6, true);
    byok_gfx_str_ui_s(90, 439, "CANCEL", 2, false);

    byok_gfx_fill_round_rect(250, 410, 206, 72, 6, true);
    byok_gfx_str_ui_s(316, 439, "DELETE", 2, true);

    metro_draw_bottom_bar("CANCEL", "DELETE", NULL, NULL);
    byok_lcd_flush();
}

static void render_name_input(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    metro_draw_sub_header(s_name_is_dir ? "new folder" : "new file", NULL,
                          wifi, bt, batt_pct, charging);

    metro_sub_str_clip(24, 114, s_name_is_dir ? "folder name:" : "file name (e.g. config.json):",
                       20, 108, BYOK_LCD_W - 20, 144, false);

    byok_gfx_round_rect(24, 148, BYOK_LCD_W - 48, 60, 6, true);
    int vis_start = (s_name_len > 28) ? (s_name_len - 28) : 0;
    byok_gfx_str7x12_s_max(38, 166, s_name_buf + vis_start, BYOK_LCD_W - 56, 2, false);
    int cur_x = 38 + (s_name_len - vis_start) * 14;
    if (cur_x < BYOK_LCD_W - 44) byok_gfx_fill_rect(cur_x + 2, 164, 4, 28, true);

    metro_sub_str_clip(24, 232, "tap keys below or type on ble/usb keyboard",
                       20, 224, BYOK_LCD_W - 20, 260, false);

    touch_kbd_draw(s_kbd_layer, "MAKE");
    metro_draw_bottom_bar("CANCEL", "CLEAR", "REFRESH", "CREATE");
    byok_lcd_flush();
}

static void render_editor(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    int ln = 0, col = 0;
    ed_pos_to_lc(s_ed_pos, &ln, &col);

    char peek[32];
    int64_t now = esp_timer_get_time() / 1000LL;
    if (now < s_ed_saved_until_ms) {
        snprintf(peek, sizeof(peek), "saved!");
    } else {
        snprintf(peek, sizeof(peek), "L%d:C%d%s", ln + 1, col + 1, s_ed_dirty ? "*" : "");
    }
    char low_name[36];
    metro_to_lower(s_ed_name, low_name, sizeof(low_name));
    metro_draw_sub_header(low_name, peek, wifi, bt, batt_pct, charging);

    // Find byte offset of s_ed_top line
    size_t i = 0;
    int cur_ln = 0;
    while (i < s_ed_len && cur_ln < s_ed_top) {
        if (s_ed_buf[i++] == '\n') cur_ln++;
    }

    int vr = ed_vis_rows();
    for (int r = 0; r < vr; r++) {
        int py = ED_Y0 + r * ED_CELL_H;
        int c = 0;
        while (i < s_ed_len && s_ed_buf[i] != '\n' && c < s_ed_left) {
            i++;
            c++;
        }
        for (int vc = 0; vc < ED_COLS; vc++) {
            bool is_cur = (cur_ln == ln && (s_ed_left + vc) == col);
            char ch = ' ';
            if (i < s_ed_len && s_ed_buf[i] != '\n') ch = s_ed_buf[i++];
            if (ch != ' ' || is_cur) {
                byok_gfx_char5x7_s(10 + vc * ED_CELL_W, py, ch, 2, is_cur);
            }
        }
        while (i < s_ed_len && s_ed_buf[i] != '\n') i++;
        if (i < s_ed_len && s_ed_buf[i] == '\n') i++;
        cur_ln++;
    }

    if (s_mode == FM_ED_MENU) {
        static const char *EM[6] = {
            "save file (^s)",
            "save & exit",
            "toggle touch keyboard",
            "delete char",
            "insert newline",
            "discard & exit",
        };
        byok_gfx_fill_rect(36, 140, BYOK_LCD_W - 72, 430, false);
        byok_gfx_round_rect(36, 140, BYOK_LCD_W - 72, 430, 8, true);
        byok_gfx_round_rect(38, 142, BYOK_LCD_W - 76, 426, 7, true);
        for (int k = 0; k < 6; k++) {
            int ry = 156 + k * 66;
            if (k == s_ed_menu_sel) byok_gfx_fill_rect(48, ry + 8, 6, 48, true);
            metro_item_str_clip(66, ry + 18, EM[k], 60, ry, BYOK_LCD_W - 50, ry + 62, (k == s_ed_menu_sel), false);
            if (k < 5) byok_gfx_hline(56, ry + 64, BYOK_LCD_W - 112, true);
        }
        metro_draw_bottom_bar("BACK", NULL, NULL, NULL);
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        byok_gfx_fill_rect(36, 200, BYOK_LCD_W - 72, 240, false);
        byok_gfx_round_rect(36, 200, BYOK_LCD_W - 72, 240, 8, true);
        byok_gfx_round_rect(38, 202, BYOK_LCD_W - 76, 236, 7, true);
        metro_item_str_clip(60, 232, "unsaved changes", 50, 220, BYOK_LCD_W - 50, 276, true, false);
        metro_sub_str_clip(60, 282, "save before closing file?", 50, 276, BYOK_LCD_W - 50, 316, false);

        byok_gfx_round_rect(58, 344, 170, 62, 6, true);
        byok_gfx_str_ui_s(96, 369, "DISCARD", 2, false);
        byok_gfx_fill_round_rect(252, 344, 170, 62, 6, true);
        byok_gfx_str_ui_s(298, 369, "SAVE", 2, true);

        metro_draw_bottom_bar("DISCARD", "STAY", "SAVE & EXIT", NULL);
    } else {
        if (s_ed_kbd) {
            touch_kbd_draw(s_kbd_layer, "RET");
        }
        metro_draw_bottom_bar("SAVE", s_ed_kbd ? "HIDE KBD" : "KBD", "MENU", "EXIT");
    }
    byok_lcd_flush();
}

static void render_server(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    metro_draw_sub_header("wi-fi share", "web/dav", wifi, bt, batt_pct, charging);

    if (!wifi) {
        byok_gfx_round_rect(24, 140, BYOK_LCD_W - 48, 220, 8, true);
        metro_item_str_clip(44, 174, "wi-fi is offline", 40, 160, BYOK_LCD_W - 40, 214, true, false);
        metro_sub_str_clip(44, 224, "connect to a 2.4ghz network in system -> wi-fi setup",
                           40, 214, BYOK_LCD_W - 40, 260, false);
        metro_sub_str_clip(44, 260, "or tap retry below to join saved wi-fi.",
                           40, 254, BYOK_LCD_W - 40, 296, false);
        metro_draw_bottom_bar("BACK", "RETRY WI-FI", "REFRESH", NULL);
    } else {
        char ip[24] = "0.0.0.0", last[64] = "ready";
        uint32_t reqs = 0;
        byok_wifi_get_ip(ip, sizeof(ip));
        web_files_get_status(last, sizeof(last), &reqs);

        char u1[56], u2[56], stat[80];
        snprintf(u1, sizeof(u1), "http://%s/", ip);
        snprintf(u2, sizeof(u2), "http://%s/dav/", ip);
        snprintf(stat, sizeof(stat), "requests: %lu   last: %.32s", (unsigned long)reqs, last);

        // Card 1: Browser Web UI
        byok_gfx_round_rect(24, 128, BYOK_LCD_W - 48, 122, 8, true);
        byok_gfx_str_ui_s(42, 146, "BROWSER WEB UI (UPLOAD / EDIT)", 2, false);
        metro_item_str_clip(42, 184, u1, 36, 174, BYOK_LCD_W - 36, 232, true, false);

        // Card 2: WebDAV Mount
        byok_gfx_round_rect(24, 274, BYOK_LCD_W - 48, 144, 8, true);
        byok_gfx_str_ui_s(42, 292, "WEBDAV DRIVE (MACOS / WINDOWS)", 2, false);
        metro_item_str_clip(42, 330, u2, 36, 320, BYOK_LCD_W - 36, 376, true, false);
        metro_sub_str_clip(42, 378, "finder: cmd+k -> paste url -> connect as guest",
                           36, 372, BYOK_LCD_W - 36, 410, false);

        // Live status
        byok_gfx_round_rect(24, 444, BYOK_LCD_W - 48, 110, 8, true);
        byok_gfx_str_ui_s(42, 464, web_files_is_running() ? "STATUS: SERVER ACTIVE" : "STATUS: STOPPED", 2, false);
        metro_sub_str_clip(42, 502, stat, 36, 492, BYOK_LCD_W - 36, 536, false);

        metro_sub_str_clip(24, 590, "tip: tap keep in bg to browse files while server stays on.",
                           20, 580, BYOK_LCD_W - 20, 626, false);

        metro_draw_bottom_bar("STOP & BACK", "KEEP IN BG", "REFRESH", NULL);
    }
    byok_lcd_flush();
}

void file_mgr_open(void) {
    snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
    s_mode = FM_BROWSE;
    s_sel = s_scroll = 0;
    reload_dir();
}

void file_mgr_close(void) {
    ed_free_buf();
    s_mode = FM_BROWSE;
}

bool file_mgr_anim_step(float dt) {
    (void)dt;
    return false; // Zero animations on E-Ink!
}

void file_mgr_render(bool wifi, bool bt, int batt_pct, bool charging) {
    switch (s_mode) {
        case FM_BROWSE:          render_browse(wifi, bt, batt_pct, charging); break;
        case FM_ACTION:          render_action(wifi, bt, batt_pct, charging); break;
        case FM_DELETE_CONFIRM:  render_delete_confirm(wifi, bt, batt_pct, charging); break;
        case FM_NAME_INPUT:      render_name_input(wifi, bt, batt_pct, charging); break;
        case FM_EDITOR:
        case FM_ED_MENU:
        case FM_ED_SAVE_CONFIRM: render_editor(wifi, bt, batt_pct, charging); break;
        case FM_SERVER:          render_server(wifi, bt, batt_pct, charging); break;
    }
}

// ============================================================================
// Actions
// ============================================================================
static void browse_activate(bool open_menu) {
    if (s_count == 0) {
        if (open_menu) { s_act_sel = 1; s_mode = FM_ACTION; }
        return;
    }
    const fm_entry_t *e = &s_entries[s_sel];
    if (open_menu) {
        s_act_sel = e->is_special ? 1 : 0;
        s_mode = FM_ACTION;
        return;
    }
    if (e->is_special && e->special_id == 1) {
        open_wifi_share();
        return;
    }
    if (e->is_special && e->special_id == 2) {
        go_parent_dir();
        return;
    }
    char full[360];
    join_path(s_dir, e->name, full, sizeof(full));
    if (e->is_dir) {
        snprintf(s_dir, sizeof(s_dir), "%.255s", full);
        s_sel = s_scroll = 0;
        reload_dir();
    } else if (!is_binary_ext(e->name) && e->size <= ED_MAX_BYTES - 1024) {
        if (!ed_open_file(full, e->name)) {
            metro_toast("EDITOR", "Failed to open file", "");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    } else {
        s_act_sel = 3; // Binary/ebook -> action menu (Delete / Wi-Fi Share)
        s_mode = FM_ACTION;
    }
}

static void exec_file_action(void) {
    if (s_act_sel == 0) {
        if (s_sel < s_count && !s_entries[s_sel].is_special) {
            if (s_entries[s_sel].is_dir) {
                browse_activate(false);
                s_mode = FM_BROWSE;
            } else {
                char full[360];
                join_path(s_dir, s_entries[s_sel].name, full, sizeof(full));
                if (!ed_open_file(full, s_entries[s_sel].name)) s_mode = FM_BROWSE;
            }
        } else {
            s_mode = FM_BROWSE;
        }
    } else if (s_act_sel == 1 || s_act_sel == 2) {
        s_name_is_dir = (s_act_sel == 2);
        s_name_buf[0] = 0;
        s_name_len = 0;
        s_kbd_layer = TKBD_LOWER;
        s_mode = FM_NAME_INPUT;
    } else if (s_act_sel == 3) {
        if (s_sel < s_count && !s_entries[s_sel].is_special) {
            s_mode = FM_DELETE_CONFIRM;
        } else {
            s_mode = FM_BROWSE;
        }
    } else {
        open_wifi_share();
    }
}

static void submit_new_name(void) {
    if (s_name_len == 0) {
        s_mode = FM_BROWSE;
        return;
    }
    char full[360];
    join_path(s_dir, s_name_buf, full, sizeof(full));
    if (s_name_is_dir) {
        mkdir(full, 0775);
        reload_dir();
        s_mode = FM_BROWSE;
    } else {
        FILE *f = fopen(full, "wb");
        if (f) fclose(f);
        reload_dir();
        if (!ed_open_file(full, s_name_buf)) s_mode = FM_BROWSE;
    }
}

static void do_delete_selected(void) {
    if (s_sel < s_count && !s_entries[s_sel].is_special) {
        char full[360];
        join_path(s_dir, s_entries[s_sel].name, full, sizeof(full));
        rm_rf_local(full);
        reload_dir();
    }
    s_mode = FM_BROWSE;
}

static void exec_ed_menu(void) {
    switch (s_ed_menu_sel) {
        case 0:
            ed_save_file();
            s_mode = FM_EDITOR;
            break;
        case 1:
            ed_save_file();
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
            break;
        case 2:
            s_ed_kbd = !s_ed_kbd;
            ed_sync_viewport();
            s_mode = FM_EDITOR;
            break;
        case 3:
            ed_backspace();
            s_mode = FM_EDITOR;
            break;
        case 4:
            ed_insert_char('\n');
            s_mode = FM_EDITOR;
            break;
        case 5:
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
            break;
    }
}

// ============================================================================
// Touch Input Handler (Primary on PaperMono-Lite)
// ============================================================================
bool file_mgr_handle_touch(const m5p_touch_event_t *tev) {
    if (!tev || tev->kind == M5P_TOUCH_NONE) return true;
    int x = tev->x;
    int y = tev->y;
    int sw = BYOK_LCD_W;
    int sh = BYOK_LCD_H;
    bool is_tap = (tev->kind == M5P_TOUCH_TAP);
    bool is_long = (tev->kind == M5P_TOUCH_LONG);

    // Top-left back arrow tap (x < 72, y < 96)
    if (is_tap && x < 72 && y >= 36 && y < 96) {
        if (s_mode == FM_BROWSE) {
            return go_parent_dir();
        } else if (s_mode == FM_EDITOR) {
            if (s_ed_dirty) s_mode = FM_ED_SAVE_CONFIRM;
            else { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
            return true;
        } else if (s_mode == FM_ED_MENU || s_mode == FM_ED_SAVE_CONFIRM) {
            s_mode = FM_EDITOR;
            return true;
        } else if (s_mode == FM_SERVER) {
            reload_dir();
            s_mode = FM_BROWSE;
            return true;
        } else {
            s_mode = FM_BROWSE;
            return true;
        }
    }

    if (s_mode == FM_BROWSE) {
        if (!byok_sd_is_mounted()) {
            if (is_tap && y >= sh - 58) {
                int slot = (x * 3) / sw;
                if (slot == 0) return false;
                if (slot == 1) reload_dir();
                if (slot == 2) m5p_lcd_flush_full();
            }
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_UP) {
            s_scroll += FM_VIS_ROWS;
            if (s_scroll >= s_count) s_scroll = (s_count > FM_VIS_ROWS) ? (s_count - FM_VIS_ROWS) : 0;
            s_sel = s_scroll;
            clamp_browse_scroll();
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_DOWN) {
            s_scroll -= FM_VIS_ROWS;
            if (s_scroll < 0) s_scroll = 0;
            s_sel = s_scroll;
            clamp_browse_scroll();
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_RIGHT) {
            return go_parent_dir();
        }
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) { // PREV
                s_scroll -= FM_VIS_ROWS;
                if (s_scroll < 0) s_scroll = 0;
                s_sel = s_scroll;
                clamp_browse_scroll();
            } else if (slot == 1) { // NEXT
                if (s_scroll + FM_VIS_ROWS < s_count) s_scroll += FM_VIS_ROWS;
                s_sel = s_scroll;
                clamp_browse_scroll();
            } else if (slot == 2) { // MENU
                browse_activate(true);
            } else { // SHARE
                open_wifi_share();
            }
            return true;
        }
        if ((is_tap || is_long) && y >= FM_LIST_Y0 && y < FM_LIST_Y0 + FM_VIS_ROWS * FM_ROW_H) {
            int row = (y - FM_LIST_Y0) / FM_ROW_H;
            int idx = s_scroll + row;
            if (idx >= 0 && idx < s_count) {
                s_sel = idx;
                browse_activate(is_long);
            }
        }
    } else if (s_mode == FM_ACTION) {
        if (is_tap && y >= sh - 58) {
            int slot = (x * 2) / sw;
            if (slot == 0) s_mode = FM_BROWSE;
            else m5p_lcd_flush_full();
        } else if (is_tap && y >= 112 && y < 112 + 5 * 76) {
            s_act_sel = (y - 112) / 76;
            exec_file_action();
        }
    } else if (s_mode == FM_DELETE_CONFIRM) {
        if (is_tap) {
            if (y >= 410 && y <= 486) {
                if (x < sw / 2) s_mode = FM_BROWSE;
                else do_delete_selected();
            } else if (y >= sh - 58) {
                if (x < sw / 2) s_mode = FM_BROWSE;
                else do_delete_selected();
            }
        }
    } else if (s_mode == FM_NAME_INPUT) {
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) s_mode = FM_BROWSE;
            else if (slot == 1) { s_name_len = 0; s_name_buf[0] = 0; }
            else if (slot == 2) m5p_lcd_flush_full();
            else submit_new_name();
        } else if (is_tap) {
            int k = touch_kbd_hit(x, y, &s_kbd_layer);
            if (k == '\n') submit_new_name();
            else if (k == '\b') { if (s_name_len > 0) s_name_buf[--s_name_len] = 0; }
            else if (k >= 32 && k <= 126 && k != '/' && s_name_len < 72) {
                s_name_buf[s_name_len++] = (char)k;
                s_name_buf[s_name_len] = 0;
            }
        }
    } else if (s_mode == FM_EDITOR) {
        if (tev->kind == M5P_TOUCH_SWIPE_UP) {
            ed_move_vertical(ed_vis_rows() / 2);
            return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_DOWN) {
            ed_move_vertical(-(ed_vis_rows() / 2));
            return true;
        }
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0) {
                ed_save_file();
            } else if (slot == 1) {
                s_ed_kbd = !s_ed_kbd;
                ed_sync_viewport();
            } else if (slot == 2) {
                s_ed_menu_sel = 0;
                s_mode = FM_ED_MENU;
            } else {
                if (s_ed_dirty) s_mode = FM_ED_SAVE_CONFIRM;
                else { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
            }
        } else if (is_tap && s_ed_kbd && y >= TOUCH_KBD_Y0 - 4 && y < TOUCH_KBD_Y1) {
            int k = touch_kbd_hit(x, y, &s_kbd_layer);
            if (k == '\n') ed_insert_char('\n');
            else if (k == '\b') ed_backspace();
            else if (k >= 32 && k <= 126) ed_insert_char((char)k);
        } else if (is_tap && y >= ED_Y0 && y < ED_Y0 + ed_vis_rows() * ED_CELL_H) {
            int row = (y - ED_Y0) / ED_CELL_H;
            int col = (x - 10) / ED_CELL_W;
            if (col < 0) col = 0;
            if (col >= ED_COLS) col = ED_COLS - 1;
            s_ed_pos = ed_lc_to_pos(s_ed_top + row, s_ed_left + col);
            ed_sync_viewport();
        }
    } else if (s_mode == FM_ED_MENU) {
        if (is_tap && y >= sh - 58) {
            s_mode = FM_EDITOR;
        } else if (is_tap && y >= 156 && y < 156 + 6 * 66) {
            s_ed_menu_sel = (y - 156) / 66;
            exec_ed_menu();
        } else if (is_tap) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        if (is_tap) {
            if (y >= 344 && y <= 410) {
                if (x < sw / 2) { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
                else { ed_save_file(); ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
            } else if (y >= sh - 58) {
                int slot = (x * 3) / sw;
                if (slot == 0) { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
                else if (slot == 1) s_mode = FM_EDITOR;
                else { ed_save_file(); ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
            }
        }
    } else if (s_mode == FM_SERVER) {
        if (is_tap && y >= sh - 58) {
            int slot = (x * 3) / sw;
            if (!byok_wifi_is_connected()) {
                if (slot == 0) { reload_dir(); s_mode = FM_BROWSE; }
                else if (slot == 1) open_wifi_share();
                else m5p_lcd_flush_full();
            } else {
                if (slot == 0) { web_files_stop(); reload_dir(); s_mode = FM_BROWSE; }
                else if (slot == 1) { reload_dir(); s_mode = FM_BROWSE; }
                else m5p_lcd_flush_full();
            }
        }
    }
    return true;
}

// ============================================================================
// Side Button & External Keyboard Input Handlers
// ============================================================================
bool file_mgr_handle_btn(const byok_btn_event_t *bev) {
    if (s_mode == FM_BROWSE) {
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            if (s_count > 0) { s_sel = (s_sel + s_count - 1) % s_count; clamp_browse_scroll(); }
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            if (s_count > 0) { s_sel = (s_sel + 1) % s_count; clamp_browse_scroll(); }
        } else if (bev->id == BYOK_BTN_EXECUTE && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_LONG)) {
            browse_activate(bev->kind == BYOK_BTN_EVT_LONG);
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            return go_parent_dir();
        }
    } else if (s_mode == FM_ACTION) {
        if (bev->id == BYOK_BTN_UP) s_act_sel = (s_act_sel + 4) % 5;
        else if (bev->id == BYOK_BTN_DOWN) s_act_sel = (s_act_sel + 1) % 5;
        else if (bev->id == BYOK_BTN_EXECUTE) exec_file_action();
        else if (bev->id == BYOK_BTN_POWER) s_mode = FM_BROWSE;
    } else if (s_mode == FM_DELETE_CONFIRM) {
        if (bev->id == BYOK_BTN_EXECUTE) do_delete_selected();
        else if (bev->id == BYOK_BTN_POWER) s_mode = FM_BROWSE;
    } else if (s_mode == FM_NAME_INPUT) {
        if (bev->id == BYOK_BTN_EXECUTE) submit_new_name();
        else if (bev->id == BYOK_BTN_POWER) s_mode = FM_BROWSE;
    } else if (s_mode == FM_EDITOR) {
        if (bev->id == BYOK_BTN_UP) ed_move_vertical(-5);
        else if (bev->id == BYOK_BTN_DOWN) ed_move_vertical(5);
        else if (bev->id == BYOK_BTN_EXECUTE) { s_ed_menu_sel = 0; s_mode = FM_ED_MENU; }
        else if (bev->id == BYOK_BTN_POWER) {
            if (s_ed_dirty) s_mode = FM_ED_SAVE_CONFIRM;
            else { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
        }
    } else if (s_mode == FM_ED_MENU) {
        if (bev->id == BYOK_BTN_UP) s_ed_menu_sel = (s_ed_menu_sel + 5) % 6;
        else if (bev->id == BYOK_BTN_DOWN) s_ed_menu_sel = (s_ed_menu_sel + 1) % 6;
        else if (bev->id == BYOK_BTN_EXECUTE) exec_ed_menu();
        else if (bev->id == BYOK_BTN_POWER) s_mode = FM_EDITOR;
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        if (bev->id == BYOK_BTN_EXECUTE) { ed_save_file(); ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
        else if (bev->id == BYOK_BTN_POWER) s_mode = FM_EDITOR;
    } else if (s_mode == FM_SERVER) {
        if (bev->id == BYOK_BTN_EXECUTE) {
            if (!byok_wifi_is_connected()) open_wifi_share();
            else { reload_dir(); s_mode = FM_BROWSE; }
        } else if (bev->id == BYOK_BTN_POWER) {
            web_files_stop();
            reload_dir();
            s_mode = FM_BROWSE;
        }
    }
    return true;
}

bool file_mgr_handle_key(const byok_key_t *kev) {
    if (s_mode == FM_BROWSE) {
        if (kev->kind == BYOK_KEY_UP && s_count > 0) { s_sel = (s_sel + s_count - 1) % s_count; clamp_browse_scroll(); }
        else if (kev->kind == BYOK_KEY_DOWN && s_count > 0) { s_sel = (s_sel + 1) % s_count; clamp_browse_scroll(); }
        else if (kev->kind == BYOK_KEY_ENTER) browse_activate(false);
        else if (kev->kind == BYOK_KEY_TAB || kev->kind == BYOK_KEY_F2) browse_activate(true);
        else if (kev->kind == BYOK_KEY_DEL && s_sel < s_count && !s_entries[s_sel].is_special) s_mode = FM_DELETE_CONFIRM;
        else if (kev->kind == BYOK_KEY_ESC || kev->kind == BYOK_KEY_BKSP) {
            if (!go_parent_dir() && kev->kind == BYOK_KEY_ESC) return false;
        }
    } else if (s_mode == FM_ACTION) {
        if (kev->kind == BYOK_KEY_UP) s_act_sel = (s_act_sel + 4) % 5;
        else if (kev->kind == BYOK_KEY_DOWN) s_act_sel = (s_act_sel + 1) % 5;
        else if (kev->kind == BYOK_KEY_ENTER) exec_file_action();
        else if (kev->kind == BYOK_KEY_ESC) s_mode = FM_BROWSE;
    } else if (s_mode == FM_DELETE_CONFIRM) {
        if (kev->kind == BYOK_KEY_ENTER || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'y' || kev->ch == 'Y'))) do_delete_selected();
        else if (kev->kind == BYOK_KEY_ESC || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'n' || kev->ch == 'N'))) s_mode = FM_BROWSE;
    } else if (s_mode == FM_NAME_INPUT) {
        if (kev->kind == BYOK_KEY_ENTER) submit_new_name();
        else if (kev->kind == BYOK_KEY_ESC) s_mode = FM_BROWSE;
        else if (kev->kind == BYOK_KEY_BKSP) { if (s_name_len > 0) s_name_buf[--s_name_len] = 0; }
        else if (kev->kind == BYOK_KEY_CHAR && !kev->ctrl && kev->ch >= 32 && kev->ch <= 126 && kev->ch != '/' && s_name_len < 72) {
            s_name_buf[s_name_len++] = kev->ch;
            s_name_buf[s_name_len] = 0;
        }
    } else if (s_mode == FM_EDITOR) {
        if (kev->ctrl && kev->kind == BYOK_KEY_CHAR && (kev->ch == 0x13 || kev->ch == 's' || kev->ch == 'S')) {
            ed_save_file();
        } else if ((kev->ctrl && kev->kind == BYOK_KEY_CHAR && (kev->ch == 0x11 || kev->ch == 'q' || kev->ch == 'Q')) ||
                   kev->kind == BYOK_KEY_ESC) {
            if (s_ed_dirty) s_mode = FM_ED_SAVE_CONFIRM;
            else { ed_free_buf(); reload_dir(); s_mode = FM_BROWSE; }
        } else if (kev->kind == BYOK_KEY_UP) ed_move_vertical(-1);
        else if (kev->kind == BYOK_KEY_DOWN) ed_move_vertical(1);
        else if (kev->kind == BYOK_KEY_PGUP) ed_move_vertical(-ed_vis_rows());
        else if (kev->kind == BYOK_KEY_PGDN) ed_move_vertical(ed_vis_rows());
        else if (kev->kind == BYOK_KEY_LEFT) { if (s_ed_pos > 0) s_ed_pos--; ed_sync_viewport(); }
        else if (kev->kind == BYOK_KEY_RIGHT) { if (s_ed_pos < s_ed_len) s_ed_pos++; ed_sync_viewport(); }
        else if (kev->kind == BYOK_KEY_HOME) { while (s_ed_pos > 0 && s_ed_buf[s_ed_pos - 1] != '\n') s_ed_pos--; ed_sync_viewport(); }
        else if (kev->kind == BYOK_KEY_END) { while (s_ed_pos < s_ed_len && s_ed_buf[s_ed_pos] != '\n') s_ed_pos++; ed_sync_viewport(); }
        else if (kev->kind == BYOK_KEY_ENTER) ed_insert_char('\n');
        else if (kev->kind == BYOK_KEY_TAB) { ed_insert_char(' '); ed_insert_char(' '); }
        else if (kev->kind == BYOK_KEY_BKSP) ed_backspace();
        else if (kev->kind == BYOK_KEY_DEL) ed_delete_at();
        else if (kev->kind == BYOK_KEY_CHAR && !kev->ctrl && kev->ch >= 32 && kev->ch <= 126) ed_insert_char(kev->ch);
    } else if (s_mode == FM_ED_MENU) {
        if (kev->kind == BYOK_KEY_UP) s_ed_menu_sel = (s_ed_menu_sel + 5) % 6;
        else if (kev->kind == BYOK_KEY_DOWN) s_ed_menu_sel = (s_ed_menu_sel + 1) % 6;
        else if (kev->kind == BYOK_KEY_ENTER) exec_ed_menu();
        else if (kev->kind == BYOK_KEY_ESC) s_mode = FM_EDITOR;
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        if (kev->kind == BYOK_KEY_ENTER || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'y' || kev->ch == 'Y'))) {
            ed_save_file(); ed_free_buf(); reload_dir(); s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'n' || kev->ch == 'N')) {
            ed_free_buf(); reload_dir(); s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_ESC) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_SERVER) {
        if (kev->kind == BYOK_KEY_ENTER) { reload_dir(); s_mode = FM_BROWSE; }
        else if (kev->kind == BYOK_KEY_ESC) { web_files_stop(); reload_dir(); s_mode = FM_BROWSE; }
    }
    return true;
}
