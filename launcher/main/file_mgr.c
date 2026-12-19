// TomatOS On-Device SD File Manager + 48x9 Text Viewer/Editor + Wireless Web/WebDAV UI

#include "file_mgr.h"
#include "ui_anim.h"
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

#define FM_MAX_ENTRIES 96
#define FM_VIS_ROWS    5
#define ED_MAX_BYTES   65536
#define ED_COLS        48
#define ED_ROWS        9

typedef enum {
    FM_BROWSE = 0,
    FM_ACTION,
    FM_DELETE_CONFIRM,
    FM_NAME_INPUT,
    FM_EDITOR,
    FM_ED_MENU,
    FM_ED_PICK_CHAR,
    FM_ED_SAVE_CONFIRM,
    FM_SERVER,
} fm_mode_t;

typedef struct {
    char     name[80];
    bool     is_dir;
    bool     is_special; // 1 = Wi-Fi Share, 2 = ".."
    uint8_t  special_id;
    uint32_t size;
} fm_entry_t;

static fm_mode_t  s_mode = FM_BROWSE;
static char       s_dir[192] = BYOK_SD_MOUNT;
static fm_entry_t s_entries[FM_MAX_ENTRIES];
static int        s_count = 0;
static int        s_sel = 0;
static int        s_scroll = 0;
static int        s_act_sel = 0;
static ui_list_anim_t s_fm_anim = {0};
static ui_list_anim_t s_act_anim = {0};

// Name input (New File / New Folder)
static bool       s_name_is_dir = false;
static char       s_name_buf[64] = "";
static int        s_name_len = 0;
static int        s_picker_idx = 0;
static const char NAME_CHARSET[] =
    "abcdefghijklmnopqrstuvwxyz0123456789._-ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const char ED_CHARSET[] =
    " abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\"':,{}[]-_/\\.=+!@#$%^&*()";

// Editor state (PSRAM-backed)
static char      *s_ed_buf = NULL;
static size_t     s_ed_len = 0;
static size_t     s_ed_pos = 0;
static bool       s_ed_dirty = false;
static char       s_ed_path[256] = "";
static char       s_ed_name[80] = "";
static int        s_ed_top = 0;
static int        s_ed_left = 0;
static int        s_ed_menu_sel = 0;
static int64_t    s_ed_saved_until_ms = 0;

static void draw_ptr(int x, int y) {
    static const uint8_t tri[5] = {0x4, 0x6, 0x7, 0x6, 0x4};
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 3; c++) {
            if ((tri[r] >> (2 - c)) & 1) byok_gfx_pixel(x + c, y + r, true);
        }
    }
}

static void draw_footer(const char *msg) {
    byok_gfx_hline(0, 68, BYOK_LCD_W, true);
    byok_gfx_fill_rect(0, 69, BYOK_LCD_W, 11, false);
    if (msg) byok_gfx_str_ui_max(4, 71, msg, BYOK_LCD_W - 4, false);
}

static bool is_root_dir(void) {
    return strcmp(s_dir, BYOK_SD_MOUNT) == 0;
}

static void join_path(const char *dir, const char *name, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%.160s/%.80s", dir, name);
}

static int cmp_fm(const void *a, const void *b) {
    const fm_entry_t *ea = (const fm_entry_t *)a;
    const fm_entry_t *eb = (const fm_entry_t *)b;
    if (ea->is_special != eb->is_special) return ea->is_special ? -1 : 1;
    if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
    return strcasecmp(ea->name, eb->name);
}

static void reload_dir(void) {
    s_count = 0;
    if (!byok_sd_is_mounted()) {
        byok_sd_mount();
    }
    if (!byok_sd_is_mounted()) {
        s_sel = s_scroll = 0;
        return;
    }

    if (is_root_dir()) {
        fm_entry_t *e = &s_entries[s_count++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "Wi-Fi Share (Web/DAV)");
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
        char full[280];
        while ((de = readdir(d)) != NULL && s_count < FM_MAX_ENTRIES) {
            // Hide dot-files / macOS Spotlight/Trashes metadata clutter
            if (de->d_name[0] == '.') continue;
            join_path(s_dir, de->d_name, full, sizeof(full));
            struct stat st = {0};
            if (stat(full, &st) != 0) continue;
            fm_entry_t *e = &s_entries[s_count++];
            memset(e, 0, sizeof(*e));
            snprintf(e->name, sizeof(e->name), "%.79s", de->d_name);
            e->is_dir = S_ISDIR(st.st_mode);
            e->size = e->is_dir ? 0 : (uint32_t)st.st_size;
        }
        closedir(d);
    }

    if (s_count > 1) {
        qsort(&s_entries[1], (size_t)(s_count - 1), sizeof(fm_entry_t), cmp_fm);
    }
    if (s_sel >= s_count) s_sel = s_count > 0 ? s_count - 1 : 0;
    if (s_sel < 0) s_sel = 0;
    if (s_scroll > s_sel) s_scroll = s_sel;
}

static bool rm_rf_local(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0;
    DIR *d = opendir(path);
    if (!d) return false;
    struct dirent *de;
    char child[320];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(child, sizeof(child), "%.200s/%.110s", path, de->d_name);
        rm_rf_local(child);
    }
    closedir(d);
    return rmdir(path) == 0;
}

static bool is_binary_ext(const char *name) {
    size_t l = strlen(name);
    if (l < 4) return false;
    const char *e = name + l - 4;
    return (strcasecmp(e, ".bin") == 0 || strcasecmp(e, ".png") == 0 ||
            strcasecmp(e, ".jpg") == 0 || strcasecmp(e, ".elf") == 0);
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
    s_ed_saved_until_ms = 0;

    FILE *f = fopen(path, "rb");
    if (f) {
        char tmp[512];
        size_t rd;
        while ((rd = fread(tmp, 1, sizeof(tmp), f)) > 0 && s_ed_len + 1 < ED_MAX_BYTES) {
            for (size_t i = 0; i < rd && s_ed_len + 1 < ED_MAX_BYTES; i++) {
                char c = tmp[i];
                if (c == '\r') continue; // Normalize CRLF -> LF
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
        s_ed_saved_until_ms = (esp_timer_get_time() / 1000LL) + 1500;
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
    ed_pos_to_lc(s_ed_pos, &ln, &col);
    if (ln < s_ed_top) s_ed_top = ln;
    if (ln >= s_ed_top + ED_ROWS) s_ed_top = ln - ED_ROWS + 1;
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
            byok_gfx_toast("WI-FI IS OFF", "Enable Wi-Fi in Settings", "then open Wi-Fi Share");
            vTaskDelay(pdMS_TO_TICKS(1500));
            return;
        }
        byok_gfx_toast("WI-FI SHARE", "Connecting saved Wi-Fi...", "");
        byok_wifi_autoconnect(7000, NULL, 0);
    }
    if (byok_wifi_is_connected()) {
        web_files_start();
    }
    s_mode = FM_SERVER;
}

// ============================================================================
// Rendering
// ============================================================================
static void fmt_size(uint32_t sz, char *out, size_t len) {
    if (sz >= 1048576) snprintf(out, len, "%lu.%luM", (unsigned long)(sz / 1048576), (unsigned long)((sz % 1048576) * 10 / 1048576));
    else if (sz >= 1024) snprintf(out, len, "%luK", (unsigned long)(sz / 1024));
    else snprintf(out, len, "%luB", (unsigned long)sz);
}

static void fm_format_entry(int idx, char *disp, size_t disp_sz, char *tag, size_t tag_sz) {
    const fm_entry_t *e = &s_entries[idx];
    if (e->is_special && e->special_id == 1) {
        snprintf(disp, disp_sz, "%s", e->name);
        snprintf(tag, tag_sz, web_files_is_running() ? "ON" : "OFF");
    } else if (e->is_special && e->special_id == 2) {
        snprintf(disp, disp_sz, "..");
        snprintf(tag, tag_sz, "UP");
    } else if (e->is_dir) {
        snprintf(disp, disp_sz, "%.78s/", e->name);
        snprintf(tag, tag_sz, "DIR");
    } else {
        snprintf(disp, disp_sz, "%.79s", e->name);
        fmt_size(e->size, tag, tag_sz);
    }
}

static void fm_sync_targets(void) {
    if (s_mode == FM_BROWSE && s_count > 0) {
        if (s_sel < s_scroll) s_scroll = s_sel;
        if (s_sel >= s_scroll + FM_VIS_ROWS) s_scroll = s_sel - FM_VIS_ROWS + 1;
        char disp[88], tag[16];
        fm_format_entry(s_sel, disp, sizeof(disp), tag, sizeof(tag));
        int tx = BYOK_LCD_W - byok_gfx_ui_width(tag) - 8;
        int max_pw = (tx - 5) - 4;
        int pw = byok_gfx_ui_width(disp) + 9;
        if (pw > max_pw) pw = max_pw;
        if (pw < 18) pw = 18;
        float ty = 14.0f + (float)((s_sel - s_scroll) * 10) - 2.0f;
        ui_list_anim_target(&s_fm_anim, ty, (float)pw, (float)(s_scroll * 10));
    } else if (s_mode == FM_ACTION) {
        static const char *ACTS[5] = {
            "Open / Edit", "New File", "New Folder", "Delete Selected", "Wi-Fi Share (Web/DAV)",
        };
        int pw = byok_gfx_ui_width(ACTS[s_act_sel]) + 9;
        float ty = 14.0f + (float)(s_act_sel * 10) - 2.0f;
        ui_list_anim_target(&s_act_anim, ty, (float)pw, 0.0f);
    }
}

bool file_mgr_anim_step(float dt) {
    fm_sync_targets();
    if (s_mode == FM_BROWSE) return ui_list_anim_step(&s_fm_anim, dt);
    if (s_mode == FM_ACTION) return ui_list_anim_step(&s_act_anim, dt);
    return false;
}

static void render_browse(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    char hdr[40];
    const char *rel = s_dir + strlen(BYOK_SD_MOUNT);
    if (!rel[0]) snprintf(hdr, sizeof(hdr), "FILES /");
    else snprintf(hdr, sizeof(hdr), "FILES %.20s", rel);
    byok_gfx_statusbar_icons(hdr, wifi, bt, batt_pct, charging);

    if (!byok_sd_is_mounted()) {
        byok_gfx_str_ui(8, 28, "No SD card mounted.", false);
        draw_footer("PWR:Back");
        byok_lcd_flush();
        return;
    }

    fm_sync_targets();
    int sx = ui_roundi(s_fm_anim.slide_x.val);
    int sy_px = ui_roundi(s_fm_anim.scroll_y.val);
    const int clip_y0 = 11, clip_y1 = 67;

    for (int idx = 0; idx < s_count; idx++) {
        int y = 14 + idx * 10 - sy_px;
        if (y + 8 < clip_y0 || y > clip_y1) continue;

        char tag[16] = "", disp[88] = "";
        fm_format_entry(idx, disp, sizeof(disp), tag, sizeof(tag));

        int tx = BYOK_LCD_W - byok_gfx_ui_width(tag) - 8;
        byok_gfx_str_ui_clip(8 + sx, y, disp, 4, clip_y0, tx - 5, clip_y1, false);
        byok_gfx_str_ui_clip(tx + sx, y, tag, tx - 2, clip_y0, 234, clip_y1, false);
    }

    if (s_count > 0 && s_fm_anim.inited) {
        byok_gfx_invert_round_rect_clip(
            4 + sx, ui_roundi(s_fm_anim.cur_y.val),
            ui_roundi(s_fm_anim.cur_w.val), 9, 2,
            0, clip_y0, 234, clip_y1);
    }

    byok_gfx_scrollbar_f(236, 13, 52, (float)s_count, (float)FM_VIS_ROWS,
                         s_fm_anim.scroll_y.val / 10.0f);

    draw_footer("EXEC:Open   HOLD/Tab:Menu   PWR:Back");
    byok_lcd_flush();
}

static void render_action(bool wifi, bool bt, int batt_pct, bool charging) {
    static const char *ACTS[5] = {
        "Open / Edit",
        "New File",
        "New Folder",
        "Delete Selected",
        "Wi-Fi Share (Web/DAV)",
    };
    byok_gfx_clear(true);
    char hdr[40];
    if (s_sel < s_count && !s_entries[s_sel].is_special) {
        snprintf(hdr, sizeof(hdr), "%.22s", s_entries[s_sel].name);
    } else {
        snprintf(hdr, sizeof(hdr), "FILE MENU");
    }
    byok_gfx_statusbar_icons(hdr, wifi, bt, batt_pct, charging);
    fm_sync_targets();
    int sx = ui_roundi(s_act_anim.slide_x.val);
    for (int i = 0; i < 5; i++) {
        int y = 14 + i * 10;
        byok_gfx_str_ui_clip(8 + sx, y, ACTS[i], 4, 11, 234, 67, false);
    }
    if (s_act_anim.inited) {
        byok_gfx_invert_round_rect_clip(
            4 + sx, ui_roundi(s_act_anim.cur_y.val),
            ui_roundi(s_act_anim.cur_w.val), 9, 2,
            0, 11, 234, 67);
    }
    draw_footer("EXEC:Select   PWR:Cancel");
    byok_lcd_flush();
}

static void render_delete_confirm(void) {
    byok_gfx_clear(true);
    byok_gfx_statusbar("CONFIRM DELETE", "");
    byok_gfx_str_ui(8, 22, "Delete permanently?", false);
    if (s_sel < s_count) {
        byok_gfx_str_ui_max(8, 36, s_entries[s_sel].name, BYOK_LCD_W - 8, false);
    }
    draw_footer("EXEC / Y: Delete    PWR / N: Cancel");
    byok_lcd_flush();
}

static void render_name_input(void) {
    byok_gfx_clear(true);
    byok_gfx_statusbar(s_name_is_dir ? "NEW FOLDER" : "NEW FILE", "");
    byok_gfx_rect(4, 18, 232, 13, true);
    int cx = byok_gfx_str_ui_max(8, 22, s_name_buf, 228, false);
    if (cx < 230) byok_gfx_fill_rect(cx, 22, 4, 6, true);

    char p[56];
    snprintf(p, sizeof(p), "Char:[%c]  UP/DN:Pick  EXEC:+  LIGHT:Del",
             NAME_CHARSET[s_picker_idx]);
    byok_gfx_str_ui_max(4, 40, p, BYOK_LCD_W - 4, false);
    byok_gfx_str_ui(4, 52, "Or type name on BLE / USB keyboard", false);
    draw_footer("HOLD EXEC / Enter: Create    PWR / Esc: Back");
    byok_lcd_flush();
}

static void render_editor(void) {
    byok_gfx_clear(true);
    int ln = 0, col = 0;
    ed_pos_to_lc(s_ed_pos, &ln, &col);

    char left[40], right[32];
    snprintf(left, sizeof(left), "%.26s%s", s_ed_name, s_ed_dirty ? "*" : "");
    int64_t now = esp_timer_get_time() / 1000LL;
    if (now < s_ed_saved_until_ms) {
        snprintf(right, sizeof(right), "SAVED!");
    } else {
        snprintf(right, sizeof(right), "L%d:C%d", ln + 1, col + 1);
    }
    byok_gfx_statusbar(left, right);

    // Find byte offset of s_ed_top line
    size_t i = 0;
    int cur_ln = 0;
    while (i < s_ed_len && cur_ln < s_ed_top) {
        if (s_ed_buf[i++] == '\n') cur_ln++;
    }

    for (int r = 0; r < ED_ROWS; r++) {
        int py = 13 + r * 7;
        int c = 0;
        // Skip s_ed_left columns on this line
        while (i < s_ed_len && s_ed_buf[i] != '\n' && c < s_ed_left) {
            i++;
            c++;
        }
        // Draw up to ED_COLS visible characters
        for (int vc = 0; vc < ED_COLS; vc++) {
            bool is_cur = (cur_ln == ln && (s_ed_left + vc) == col);
            char ch = ' ';
            if (i < s_ed_len && s_ed_buf[i] != '\n') {
                ch = s_ed_buf[i++];
            }
            if (ch != ' ' || is_cur) {
                byok_gfx_char5x7(vc * 5, py, ch, is_cur);
            }
        }
        // Advance past rest of line to next '\n'
        while (i < s_ed_len && s_ed_buf[i] != '\n') i++;
        if (i < s_ed_len && s_ed_buf[i] == '\n') {
            i++;
            cur_ln++;
        } else {
            // Even if EOF reached, keep cur_ln advancing so empty trailing lines don't repeat cursor
            cur_ln++;
        }
    }

    // Subtle edit overlays
    if (s_mode == FM_ED_MENU) {
        static const char *EM[6] = {
            "Save File (^S)",
            "Save & Exit",
            "Insert Char (Buttons)",
            "Delete Char",
            "Insert Newline",
            "Discard & Exit",
        };
        byok_gfx_fill_rect(44, 6, 152, 68, false);
        byok_gfx_rect(44, 6, 152, 68, true);
        for (int k = 0; k < 6; k++) {
            int y = 10 + k * 10;
            if (k == s_ed_menu_sel) draw_ptr(49, y);
            byok_gfx_str_ui(55, y, EM[k], false);
        }
    } else if (s_mode == FM_ED_PICK_CHAR) {
        byok_gfx_fill_rect(0, 67, BYOK_LCD_W, 13, false);
        byok_gfx_hline(0, 67, BYOK_LCD_W, true);
        char bar[64];
        snprintf(bar, sizeof(bar), "Ins:[%c]  UP/DN:Pick  EXEC:+  LIGHT:Del  PWR:Done",
                 ED_CHARSET[s_picker_idx]);
        byok_gfx_str_ui_max(4, 71, bar, BYOK_LCD_W - 4, false);
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        byok_gfx_fill_rect(26, 20, 188, 40, false);
        byok_gfx_rect(26, 20, 188, 40, true);
        byok_gfx_str_ui(34, 26, "Unsaved changes!", false);
        byok_gfx_str_ui(34, 38, "EXEC/Y:Save  LIGHT/N:Discard", false);
        byok_gfx_str_ui(34, 49, "PWR/Esc:Stay in editor", false);
    }

    byok_lcd_flush();
}

static void render_server(bool wifi, bool bt, int batt_pct, bool charging) {
    byok_gfx_clear(true);
    byok_gfx_statusbar_icons("WI-FI FILE SERVER", wifi, bt, batt_pct, charging);

    if (!wifi) {
        byok_gfx_str_ui(6, 22, "Wi-Fi is offline!", false);
        byok_gfx_str_ui(6, 36, "Enable in Settings -> Wi-Fi Setup.", false);
        draw_footer("EXEC:Retry Wi-Fi   PWR:Back");
    } else {
        char ip[24] = "0.0.0.0", last[64] = "";
        uint32_t reqs = 0;
        byok_wifi_get_ip(ip, sizeof(ip));
        web_files_get_status(last, sizeof(last), &reqs);

        char l1[48], l2[48], l3[72];
        snprintf(l1, sizeof(l1), "Web UI:  http://%s/", ip);
        snprintf(l2, sizeof(l2), "WebDAV:  http://%s/dav/", ip);
        snprintf(l3, sizeof(l3), "Reqs:%lu  %.36s", (unsigned long)reqs, last);

        byok_gfx_str_ui(6, 15, l1, false);
        byok_gfx_str_ui(6, 27, l2, false);
        byok_gfx_str_ui(6, 39, "Finder: Cmd+K -> WebDAV URL (R/W)", false);
        byok_gfx_str_ui_max(6, 52, l3, BYOK_LCD_W - 6, false);
        draw_footer("EXEC:Keep in BG   PWR:Stop & Back");
    }
    byok_lcd_flush();
}

void file_mgr_open(void) {
    snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
    s_mode = FM_BROWSE;
    s_sel = s_scroll = 0;
    reload_dir();
    ui_list_anim_enter(&s_fm_anim, 34.0f);
    fm_sync_targets();
}

void file_mgr_close(void) {
    ed_free_buf();
    s_mode = FM_BROWSE;
}

void file_mgr_render(bool wifi, bool bt, int batt_pct, bool charging) {
    switch (s_mode) {
        case FM_BROWSE:          render_browse(wifi, bt, batt_pct, charging); break;
        case FM_ACTION:          render_action(wifi, bt, batt_pct, charging); break;
        case FM_DELETE_CONFIRM:  render_delete_confirm(); break;
        case FM_NAME_INPUT:      render_name_input(); break;
        case FM_EDITOR:
        case FM_ED_MENU:
        case FM_ED_PICK_CHAR:
        case FM_ED_SAVE_CONFIRM: render_editor(); break;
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
        char *slash = strrchr(s_dir, '/');
        if (slash && slash > s_dir + strlen(BYOK_SD_MOUNT) - 1) *slash = 0;
        if (strlen(s_dir) < strlen(BYOK_SD_MOUNT)) snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
        s_sel = s_scroll = 0;
        reload_dir();
        return;
    }
    char full[256];
    join_path(s_dir, e->name, full, sizeof(full));
    if (e->is_dir) {
        snprintf(s_dir, sizeof(s_dir), "%.191s", full);
        s_sel = s_scroll = 0;
        reload_dir();
    } else if (!is_binary_ext(e->name) && e->size <= ED_MAX_BYTES - 1024) {
        if (!ed_open_file(full, e->name)) {
            byok_gfx_toast("EDITOR", "Failed to open file", "");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    } else {
        s_act_sel = 3; // Binary/large -> offer action menu (Delete / Wi-Fi Share)
        s_mode = FM_ACTION;
    }
}

static void exec_file_action(void) {
    if (s_act_sel == 0) {
        // Open / Edit
        if (s_sel < s_count && !s_entries[s_sel].is_special) {
            if (s_entries[s_sel].is_dir) {
                browse_activate(false);
                s_mode = FM_BROWSE;
            } else {
                char full[256];
                join_path(s_dir, s_entries[s_sel].name, full, sizeof(full));
                if (!ed_open_file(full, s_entries[s_sel].name)) {
                    s_mode = FM_BROWSE;
                }
            }
        } else {
            s_mode = FM_BROWSE;
        }
    } else if (s_act_sel == 1 || s_act_sel == 2) {
        s_name_is_dir = (s_act_sel == 2);
        s_name_buf[0] = 0;
        s_name_len = 0;
        s_picker_idx = 0;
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
    char full[256];
    join_path(s_dir, s_name_buf, full, sizeof(full));
    if (s_name_is_dir) {
        mkdir(full, 0775);
        reload_dir();
        s_mode = FM_BROWSE;
    } else {
        FILE *f = fopen(full, "wb");
        if (f) fclose(f);
        reload_dir();
        if (!ed_open_file(full, s_name_buf)) {
            s_mode = FM_BROWSE;
        }
    }
}

static void exec_ed_menu(void) {
    switch (s_ed_menu_sel) {
        case 0: // Save
            ed_save_file();
            s_mode = FM_EDITOR;
            break;
        case 1: // Save & Exit
            ed_save_file();
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
            break;
        case 2: // Insert Char (Buttons)
            s_picker_idx = 1;
            s_mode = FM_ED_PICK_CHAR;
            break;
        case 3: // Delete Char
            ed_backspace();
            s_mode = FM_EDITOR;
            break;
        case 4: // Insert Newline
            ed_insert_char('\n');
            s_mode = FM_EDITOR;
            break;
        case 5: // Discard & Exit
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
            break;
    }
}

bool file_mgr_handle_btn(const byok_btn_event_t *bev) {
    if (s_mode == FM_BROWSE) {
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            if (s_count > 0) s_sel = (s_sel + s_count - 1) % s_count;
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            if (s_count > 0) s_sel = (s_sel + 1) % s_count;
        } else if (bev->id == BYOK_BTN_EXECUTE && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_LONG)) {
            browse_activate(bev->kind == BYOK_BTN_EVT_LONG);
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (!is_root_dir()) {
                char *slash = strrchr(s_dir, '/');
                if (slash && slash > s_dir + strlen(BYOK_SD_MOUNT) - 1) *slash = 0;
                if (strlen(s_dir) < strlen(BYOK_SD_MOUNT)) snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
                s_sel = s_scroll = 0;
                reload_dir();
            } else {
                return false; // Return to Main Menu
            }
        }
    } else if (s_mode == FM_ACTION) {
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_act_sel = (s_act_sel + 4) % 5;
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_act_sel = (s_act_sel + 1) % 5;
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            exec_file_action();
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_BROWSE;
        }
    } else if (s_mode == FM_DELETE_CONFIRM) {
        if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (s_sel < s_count && !s_entries[s_sel].is_special) {
                char full[256];
                join_path(s_dir, s_entries[s_sel].name, full, sizeof(full));
                rm_rf_local(full);
                reload_dir();
            }
            s_mode = FM_BROWSE;
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_BROWSE;
        }
    } else if (s_mode == FM_NAME_INPUT) {
        int n = (int)strlen(NAME_CHARSET);
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_picker_idx = (s_picker_idx + n - 1) % n;
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_picker_idx = (s_picker_idx + 1) % n;
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_LONG) {
            submit_new_name();
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (s_name_len < 60) {
                s_name_buf[s_name_len++] = NAME_CHARSET[s_picker_idx];
                s_name_buf[s_name_len] = 0;
            }
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (s_name_len > 0) s_name_buf[--s_name_len] = 0;
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_BROWSE;
        }
    } else if (s_mode == FM_EDITOR) {
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            ed_move_vertical(-1);
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            ed_move_vertical(1);
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_ed_menu_sel = 0;
            s_mode = FM_ED_MENU;
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (s_ed_dirty) {
                s_mode = FM_ED_SAVE_CONFIRM;
            } else {
                ed_free_buf();
                reload_dir();
                s_mode = FM_BROWSE;
            }
        }
    } else if (s_mode == FM_ED_MENU) {
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_ed_menu_sel = (s_ed_menu_sel + 5) % 6;
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_ed_menu_sel = (s_ed_menu_sel + 1) % 6;
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            exec_ed_menu();
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_ED_PICK_CHAR) {
        int n = (int)strlen(ED_CHARSET);
        if (bev->id == BYOK_BTN_UP && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_picker_idx = (s_picker_idx + n - 1) % n;
        } else if (bev->id == BYOK_BTN_DOWN && (bev->kind == BYOK_BTN_EVT_PRESS || bev->kind == BYOK_BTN_EVT_REPEAT)) {
            s_picker_idx = (s_picker_idx + 1) % n;
        } else if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            ed_insert_char(ED_CHARSET[s_picker_idx]);
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            ed_backspace();
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            ed_save_file();
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_SERVER) {
        if (bev->id == BYOK_BTN_EXECUTE && bev->kind == BYOK_BTN_EVT_PRESS) {
            if (!byok_wifi_is_connected()) {
                open_wifi_share();
            } else {
                // Keep Wi-Fi server running in background!
                reload_dir();
                s_mode = FM_BROWSE;
            }
        } else if (bev->id == BYOK_BTN_LIGHT && bev->kind == BYOK_BTN_EVT_PRESS) {
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
        } else if (bev->id == BYOK_BTN_POWER && bev->kind == BYOK_BTN_EVT_PRESS) {
            web_files_stop();
            reload_dir();
            s_mode = FM_BROWSE;
        }
    }
    return true;
}

bool file_mgr_handle_key(const byok_key_t *kev) {
    if (s_mode == FM_BROWSE) {
        if (kev->kind == BYOK_KEY_UP && s_count > 0) {
            s_sel = (s_sel + s_count - 1) % s_count;
        } else if (kev->kind == BYOK_KEY_DOWN && s_count > 0) {
            s_sel = (s_sel + 1) % s_count;
        } else if (kev->kind == BYOK_KEY_ENTER) {
            browse_activate(false);
        } else if (kev->kind == BYOK_KEY_TAB || kev->kind == BYOK_KEY_F2) {
            browse_activate(true);
        } else if (kev->kind == BYOK_KEY_DEL) {
            if (s_sel < s_count && !s_entries[s_sel].is_special) s_mode = FM_DELETE_CONFIRM;
        } else if (kev->kind == BYOK_KEY_ESC || kev->kind == BYOK_KEY_BKSP) {
            if (!is_root_dir()) {
                char *slash = strrchr(s_dir, '/');
                if (slash && slash > s_dir + strlen(BYOK_SD_MOUNT) - 1) *slash = 0;
                if (strlen(s_dir) < strlen(BYOK_SD_MOUNT)) snprintf(s_dir, sizeof(s_dir), "%s", BYOK_SD_MOUNT);
                s_sel = s_scroll = 0;
                reload_dir();
            } else if (kev->kind == BYOK_KEY_ESC) {
                return false;
            }
        }
    } else if (s_mode == FM_ACTION) {
        if (kev->kind == BYOK_KEY_UP) s_act_sel = (s_act_sel + 4) % 5;
        else if (kev->kind == BYOK_KEY_DOWN) s_act_sel = (s_act_sel + 1) % 5;
        else if (kev->kind == BYOK_KEY_ENTER) exec_file_action();
        else if (kev->kind == BYOK_KEY_ESC) s_mode = FM_BROWSE;
    } else if (s_mode == FM_DELETE_CONFIRM) {
        if (kev->kind == BYOK_KEY_ENTER || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'y' || kev->ch == 'Y'))) {
            if (s_sel < s_count && !s_entries[s_sel].is_special) {
                char full[256];
                join_path(s_dir, s_entries[s_sel].name, full, sizeof(full));
                rm_rf_local(full);
                reload_dir();
            }
            s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_ESC || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'n' || kev->ch == 'N'))) {
            s_mode = FM_BROWSE;
        }
    } else if (s_mode == FM_NAME_INPUT) {
        if (kev->kind == BYOK_KEY_ENTER) {
            submit_new_name();
        } else if (kev->kind == BYOK_KEY_ESC) {
            s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_BKSP) {
            if (s_name_len > 0) s_name_buf[--s_name_len] = 0;
        } else if (kev->kind == BYOK_KEY_CHAR && !kev->ctrl && kev->ch >= 32 && kev->ch <= 126 && kev->ch != '/' && s_name_len < 60) {
            s_name_buf[s_name_len++] = kev->ch;
            s_name_buf[s_name_len] = 0;
        }
    } else if (s_mode == FM_EDITOR || s_mode == FM_ED_PICK_CHAR) {
        if (kev->ctrl && kev->kind == BYOK_KEY_CHAR && (kev->ch == 0x13 || kev->ch == 's' || kev->ch == 'S')) {
            // Ctrl+S -> Save!
            ed_save_file();
        } else if ((kev->ctrl && kev->kind == BYOK_KEY_CHAR && (kev->ch == 0x11 || kev->ch == 'q' || kev->ch == 'Q')) ||
                   kev->kind == BYOK_KEY_ESC) {
            if (s_mode == FM_ED_PICK_CHAR) {
                s_mode = FM_EDITOR;
            } else if (s_ed_dirty) {
                s_mode = FM_ED_SAVE_CONFIRM;
            } else {
                ed_free_buf();
                reload_dir();
                s_mode = FM_BROWSE;
            }
        } else if (kev->kind == BYOK_KEY_UP) {
            ed_move_vertical(-1);
        } else if (kev->kind == BYOK_KEY_DOWN) {
            ed_move_vertical(1);
        } else if (kev->kind == BYOK_KEY_PGUP) {
            ed_move_vertical(-ED_ROWS);
        } else if (kev->kind == BYOK_KEY_PGDN) {
            ed_move_vertical(ED_ROWS);
        } else if (kev->kind == BYOK_KEY_LEFT) {
            if (s_ed_pos > 0) s_ed_pos--;
            ed_sync_viewport();
        } else if (kev->kind == BYOK_KEY_RIGHT) {
            if (s_ed_pos < s_ed_len) s_ed_pos++;
            ed_sync_viewport();
        } else if (kev->kind == BYOK_KEY_HOME) {
            while (s_ed_pos > 0 && s_ed_buf[s_ed_pos - 1] != '\n') s_ed_pos--;
            ed_sync_viewport();
        } else if (kev->kind == BYOK_KEY_END) {
            while (s_ed_pos < s_ed_len && s_ed_buf[s_ed_pos] != '\n') s_ed_pos++;
            ed_sync_viewport();
        } else if (kev->kind == BYOK_KEY_ENTER) {
            ed_insert_char('\n');
        } else if (kev->kind == BYOK_KEY_TAB) {
            ed_insert_char(' ');
            ed_insert_char(' ');
        } else if (kev->kind == BYOK_KEY_BKSP) {
            ed_backspace();
        } else if (kev->kind == BYOK_KEY_DEL) {
            ed_delete_at();
        } else if (kev->kind == BYOK_KEY_CHAR && !kev->ctrl && kev->ch >= 32 && kev->ch <= 126) {
            ed_insert_char(kev->ch);
        }
    } else if (s_mode == FM_ED_MENU) {
        if (kev->kind == BYOK_KEY_UP) s_ed_menu_sel = (s_ed_menu_sel + 5) % 6;
        else if (kev->kind == BYOK_KEY_DOWN) s_ed_menu_sel = (s_ed_menu_sel + 1) % 6;
        else if (kev->kind == BYOK_KEY_ENTER) exec_ed_menu();
        else if (kev->kind == BYOK_KEY_ESC) s_mode = FM_EDITOR;
    } else if (s_mode == FM_ED_SAVE_CONFIRM) {
        if (kev->kind == BYOK_KEY_ENTER || (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'y' || kev->ch == 'Y'))) {
            ed_save_file();
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_CHAR && (kev->ch == 'n' || kev->ch == 'N')) {
            ed_free_buf();
            reload_dir();
            s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_ESC) {
            s_mode = FM_EDITOR;
        }
    } else if (s_mode == FM_SERVER) {
        if (kev->kind == BYOK_KEY_ENTER) {
            reload_dir();
            s_mode = FM_BROWSE;
        } else if (kev->kind == BYOK_KEY_ESC) {
            web_files_stop();
            reload_dir();
            s_mode = FM_BROWSE;
        }
    }
    return true;
}
