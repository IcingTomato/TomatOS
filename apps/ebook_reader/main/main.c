// TomatOS Pocket E-Book Reader (07_Ebook_Reader.bin)
// Supports EPUB (native ZIP + ROM tinfl DEFLATE), MOBI/PRC (PalmDOC LZ77), and TXT/MD
// with full Chinese (12x12 & 14x14 CJK font packs in /sdcard/fonts/) + English word-wrap!
//
// Controls:
//  - Bookshelf: UP/DOWN pick book, EXEC open, LIGHT backlight, PWR exit to TomatOS
//  - Reading:   DOWN/UP next/prev page (hold to fast-turn), EXEC quick menu, LIGHT backlight, PWR bookshelf
//  - Any view:  LIGHT+EXEC return to TomatOS immediately, hold POWER to power off

#include "book_engine.h"
#include "byok_bsp.h"
#include "cjk_font.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "ebook_reader";

#define NVS_NS           "byok_rdr"
#define READ_X0          4
#define READ_X1          236
#define READ_Y0          2
#define READ_Y1          69  // Last drawable row is 68; row 69 stays blank above y=70 progress bar
#define MAX_LINES_PAGE   10
#define MAX_PAGE_STARTS  8192
#define MENU_ITEM_COUNT  7
#define LINE_GAP_MAX     5   // +0px .. +5px adjustable extra line spacing

typedef enum {
    UI_SHELF = 0,
    UI_READ,
    UI_TOC,
} rdr_ui_t;

typedef struct {
    size_t start;
    size_t end;
    int    y;
    int    h;
    bool   has_cjk;
} line_span_t;

static const char *FONT_NAMES[RDR_FONT_COUNT] = {"12px Zpix", "16px Song", "Compact EN", "10px Pixel"};
static const int   AUTO_STEPS[4]              = {0, 6, 12, 25};

static book_shelf_item_t  *s_shelf        = NULL;
static int                 s_shelf_cnt    = 0;
static int                 s_shelf_sel    = 0;
static int                 s_shelf_scroll = 0;

static book_doc_t          s_doc;
static rdr_ui_t            s_ui           = UI_SHELF;
static rdr_font_mode_t     s_font         = RDR_FONT_COMPACT;
static int                 s_line_gap     = 0; // 0..LINE_GAP_MAX extra pixels between lines
static bool                s_dark_mode    = false;
static int                 s_auto_sec     = 0; // 0=OFF, 6/12/25 sec auto-turn

static bool                s_menu_open    = false;
static int                 s_menu_sel     = 0;
static int                 s_toc_sel      = 0;
static int                 s_toc_scroll   = 0;

// Exact pre-paginated page start offsets for active chapter (computed in PSRAM in <2ms!)
static uint32_t           *s_pages        = NULL;
static int                 s_page_cnt     = 0;
static int                 s_cur_page     = 0;

static int64_t             s_last_turn_ms = 0;
static bool                s_state_dirty  = false;
static int64_t             s_last_save_ms = 0;

static int                 s_batt_pct     = -1;
static byok_charge_state_t s_chg          = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

// ---------- Preferences ----------

static void prefs_load(void) {
    s_dark_mode = byok_settings_load_dark_mode();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t fm = 0, au = 0, lg = 0;
    if (nvs_get_u8(h, "font", &fm) == ESP_OK && fm < RDR_FONT_COUNT) s_font = (rdr_font_mode_t)fm;
    if (nvs_get_u8(h, "auto", &au) == ESP_OK) s_auto_sec = au;
    if (nvs_get_u8(h, "lgap", &lg) == ESP_OK && lg <= LINE_GAP_MAX) s_line_gap = (int)lg;
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "font", (uint8_t)s_font);
        nvs_set_u8(h, "auto", (uint8_t)s_auto_sec);
        nvs_set_u8(h, "lgap", (uint8_t)s_line_gap);
        nvs_commit(h);
        nvs_close(h);
    }
    byok_settings_save_dark_mode(s_dark_mode);
}

static void flush_bookmark_now(void) {
    if (s_doc.open && s_state_dirty) {
        book_state_save(s_doc.filename, s_doc.cur_chapter, s_doc.cur_offset);
        s_state_dirty = false;
        s_last_save_ms = esp_timer_get_time() / 1000LL;
    }
}

// ---------- Mixed CJK + English Word-Wrap Layout & Pagination Engine ----------

static bool is_ascii_word_char(uint32_t cp) {
    return (cp >= '0' && cp <= '9') ||
           (cp >= 'A' && cp <= 'Z') ||
           (cp >= 'a' && cp <= 'z') ||
           cp == '\'' || cp == '-' ||
           cp == '"' || cp == '(' || cp == '[' ||
           cp == 0x2018 || cp == 0x2019 || cp == 0x201C; // keep opening quotes & apostrophes glued to their word!
}

static bool needs_cjk_row_height(uint32_t cp) {
    // Latin-1, Greek, curly quotes, dashes, arrows, and math fit inside Compact EN 9px rows;
    // circled numbers, box-drawing, Kana, CJK punctuation, and Hanzi expand row cleanly to 13px.
    return cp >= 0x2460;
}

static int font_glyph_fit_h(rdr_font_mode_t mode) {
    switch (mode) {
        case RDR_FONT_SMALL_CJK: return cjk_font_has_size(10) ? 10 : 12;
        case RDR_FONT_LARGE:     return cjk_font_has_size(16) ? 16 : 14;
        case RDR_FONT_TINY_EN:   return 8;
        default:                 return 12;
    }
}

// Layout one page starting at byte offset `start_off`, returning lines & next page offset.
// Applies user-selected s_line_gap between lines (never wasting space after the bottom line!)
// and auto-expands mixed CJK rows in Compact EN mode so lines never overlap.
static size_t layout_page(const char *buf, size_t len, size_t start_off,
                          rdr_font_mode_t mode, line_span_t *out_lines, int *out_n) {
    int base_lh    = rdr_line_height(mode);
    int base_step  = base_lh + s_line_gap;
    int base_fit_h = font_glyph_fit_h(mode);
    const int max_w = READ_X1 - READ_X0;

    const char *base = buf;
    const char *end  = buf + len;
    const char *p    = buf + start_off;
    int nlines = 0;
    int cur_y  = READ_Y0;

    // Skip stray leading blank lines at very top of a page
    while (p < end && (*p == '\n' || *p == '\r')) p++;

    while (p < end && nlines < MAX_LINES_PAGE && (cur_y + base_fit_h) <= READ_Y1) {
        // Trim leading ASCII spaces on wrapped continuation lines (preserve CJK fullwidth indent \u3000!)
        while (p < end && *p == ' ') p++;
        if (p >= end) break;
        if (*p == '\n') {
            int bh = ((mode == RDR_FONT_TINY_EN) ? 6 : (base_lh / 2 + 2)) + (s_line_gap / 2);
            if (cur_y + bh > READ_Y1) break;
            if (out_lines) out_lines[nlines] = (line_span_t){(size_t)(p - base), (size_t)(p - base), cur_y, bh, false};
            cur_y += bh;
            nlines++;
            p++;
            continue;
        }

        const char *lstart = p;
        const char *last_break = NULL;
        const char *lend = p;
        int w = 0;
        bool has_cjk = false;

        while (p < end) {
            const char *cur_pos = p;
            uint32_t cp = utf8_next(&p, end);
            if (cp == 0 || cp == '\n') {
                lend = cur_pos;
                goto finish_line;
            }
            if (cp == '\r') continue;

            int cw = rdr_char_width(cp, mode);
            if (w + cw > max_w) {
                if (last_break && last_break > lstart) {
                    lend = last_break;
                    p = last_break;
                    while (p < end && *p == ' ') p++;
                } else if (cur_pos == lstart) {
                    lend = p;
                } else {
                    lend = cur_pos;
                    p = cur_pos;
                }
                goto finish_line;
            }
            if (needs_cjk_row_height(cp)) has_cjk = true;
            w += cw;

            if (cp == ' ' || !is_ascii_word_char(cp)) {
                last_break = p;
            }
        }
        lend = p;

    finish_line:;
        int fit_h    = (mode == RDR_FONT_TINY_EN && has_cjk) ? 12 : base_fit_h;
        int row_step = (mode == RDR_FONT_TINY_EN && has_cjk) ? (13 + s_line_gap) : base_step;
        if (cur_y + fit_h > READ_Y1 && nlines > 0) {
            // Line doesn't fit on this page after CJK height expansion: rewind to start of this line!
            p = lstart;
            break;
        }
        if (out_lines) out_lines[nlines] = (line_span_t){(size_t)(lstart - base), (size_t)(lend - base), cur_y, row_step, has_cjk};
        cur_y += row_step;
        nlines++;
    }

    if (out_n) *out_n = nlines;
    return (size_t)(p - base);
}

static void rebuild_chapter_pages(size_t anchor_offset) {
    if (!s_pages) {
        s_pages = heap_caps_malloc(MAX_PAGE_STARTS * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_pages) s_pages = malloc(MAX_PAGE_STARTS * sizeof(uint32_t));
    }
    s_page_cnt = 0;
    s_cur_page = 0;
    if (!s_doc.open || !s_doc.text_buf || !s_pages) return;

    size_t off = 0;
    while (s_page_cnt < MAX_PAGE_STARTS) {
        s_pages[s_page_cnt++] = (uint32_t)off;
        size_t nxt = layout_page(s_doc.text_buf, s_doc.text_len, off, s_font, NULL, NULL);
        if (nxt <= off || nxt >= s_doc.text_len) break;
        off = nxt;
    }

    // Locate page covering anchor_offset
    for (int i = 0; i < s_page_cnt; i++) {
        if (s_pages[i] <= anchor_offset) s_cur_page = i;
        else break;
    }
    if (s_page_cnt > 0) s_doc.cur_offset = s_pages[s_cur_page];
}

// ---------- UI Renderers ----------

static void draw_top_strip(const char *left) {
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 10, false);

    int x = BYOK_LCD_W - 4;
    bool chg = (s_chg == BYOK_CHG_CHARGING);
    if (s_batt_pct >= 0) {
        char pbuf[16];
        snprintf(pbuf, sizeof(pbuf), "%d%%", s_batt_pct);
        int pw = byok_gfx_ui_width(pbuf);
        x -= pw;
        byok_gfx_str_ui(x, 2, pbuf, false);
        x -= 3;
    } else if (chg) {
        int pw = byok_gfx_ui_width("CHG");
        x -= pw;
        byok_gfx_str_ui(x, 2, "CHG", false);
        x -= 3;
    }
    x -= 15;
    byok_gfx_icon_battery(x, 1, s_batt_pct >= 0 ? s_batt_pct : (chg ? 60 : 0), chg);

    if (left) byok_gfx_str_ui_max(4, 2, left, x - 6, false);
    byok_gfx_hline(0, 10, BYOK_LCD_W, true);
}

static void render_shelf(void) {
    byok_gfx_clear(true);

    char hdr[64];
    if (s_shelf_cnt > 0) {
        snprintf(hdr, sizeof(hdr), "BOOKS (%d/%d)%s", s_shelf_sel + 1, s_shelf_cnt,
                 cjk_font_has_size(12) ? "" : " [NO CJK]");
    } else {
        snprintf(hdr, sizeof(hdr), "BOOKS (0)%s",
                 cjk_font_has_size(12) ? "" : " [NO CJK]");
    }
    draw_top_strip(hdr);

    if (s_shelf_cnt == 0) {
        byok_gfx_str_ui(6, 22, "No books in /sdcard/books/", false);
        byok_gfx_str_ui(6, 36, "Copy .epub / .mobi / .txt via", false);
        byok_gfx_str_ui(6, 48, "Disk Mode or Files -> Wi-Fi Share", false);
    } else {
        const int vis = 4;
        if (s_shelf_sel < s_shelf_scroll) s_shelf_scroll = s_shelf_sel;
        if (s_shelf_sel >= s_shelf_scroll + vis) s_shelf_scroll = s_shelf_sel - vis + 1;

        for (int row = 0; row < vis; row++) {
            int idx = s_shelf_scroll + row;
            if (idx >= s_shelf_cnt) break;
            const book_shelf_item_t *b = &s_shelf[idx];
            int y = 13 + row * 14;
            bool sel = (idx == s_shelf_sel);

            // Right format badge (EPUB / MOBI / TXT)
            const char *ftag = book_fmt_tag(b->fmt);
            int fw = (int)strlen(ftag) * 4 + 4;
            int fx = 232 - fw;

            if (sel) {
                byok_gfx_fill_rect(2, y, 3, 12, true);
                byok_gfx_fill_rect(fx, y + 2, fw, 8, true);
                byok_gfx_str4x6(fx + 2, y + 3, ftag, true);
            } else {
                byok_gfx_rect(fx, y + 2, fw, 8, true);
                byok_gfx_str4x6(fx + 2, y + 3, ftag, false);
            }

            // Render Simplified/Traditional Chinese & English title cleanly using 12px Zpix font
            rdr_draw_utf8_ellip(sel ? 8 : 6, y, b->display_name, fx - 5, RDR_FONT_COMPACT, false);
        }
        byok_gfx_scrollbar(236, 13, 54, s_shelf_cnt, vis, s_shelf_scroll);
    }

    byok_gfx_hline(0, 69, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 72, "UP/DN:Pick   EXEC:Read   PWR:TomatOS", BYOK_LCD_W - 4, false);
    byok_lcd_flush();
}

static void draw_read_menu_overlay(void) {
    const int mx = 36, my = 2, mw = 168, mh = 75;
    byok_gfx_fill_rect(mx + 2, my + 2, mw, mh, true);
    byok_gfx_fill_rect(mx, my, mw, mh, false);
    byok_gfx_rect(mx, my, mw, mh, true);

    char items[MENU_ITEM_COUNT][40];
    snprintf(items[0], sizeof(items[0]), "Chapters (%d/%d)", s_doc.cur_chapter + 1, s_doc.chapter_count);
    snprintf(items[1], sizeof(items[1]), "Font:   %s", FONT_NAMES[s_font]);
    if (s_line_gap == 0) snprintf(items[2], sizeof(items[2]), "Line:   +0px (Default)");
    else snprintf(items[2], sizeof(items[2]), "Line:   +%dpx", s_line_gap);
    snprintf(items[3], sizeof(items[3]), "Theme:  %s", s_dark_mode ? "Dark" : "Light");
    if (s_auto_sec > 0) snprintf(items[4], sizeof(items[4]), "Auto:   Every %ds", s_auto_sec);
    else snprintf(items[4], sizeof(items[4]), "Auto:   OFF");
    snprintf(items[5], sizeof(items[5]), "Back to Bookshelf");
    snprintf(items[6], sizeof(items[6]), "Return to TomatOS");

    for (int i = 0; i < MENU_ITEM_COUNT; i++) {
        int y = my + 3 + i * 10;
        if (i == s_menu_sel) {
            byok_gfx_fill_rect(mx + 4, y - 1, mw - 8, 9, true);
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, true);
        } else {
            byok_gfx_str_ui_max(mx + 8, y, items[i], mx + mw - 6, false);
        }
    }
}

static void render_read(void) {
    byok_gfx_clear(true);

    if (s_doc.open && s_doc.text_buf) {
        line_span_t lines[MAX_LINES_PAGE];
        int nlines = 0;
        layout_page(s_doc.text_buf, s_doc.text_len, s_doc.cur_offset, s_font, lines, &nlines);

        for (int i = 0; i < nlines; i++) {
            int y = lines[i].y;
            const char *p   = s_doc.text_buf + lines[i].start;
            const char *end = s_doc.text_buf + lines[i].end;
            int cx = READ_X0;
            while (p < end) {
                uint32_t cp = utf8_next(&p, end);
                if (cp == 0 || cp == '\n' || cp == '\r') break;
                int adv = rdr_char_width(cp, s_font);
                if (cx + adv > READ_X1) break;
                // Vertically align 5x7 ASCII slightly lower when sharing a row with 12x12 CJK
                int dy = (s_font == RDR_FONT_TINY_EN && lines[i].has_cjk && cp < 0x80) ? 2 : 0;
                rdr_draw_cp(cx, y + dy, cp, s_font, false);
                cx += adv;
            }
        }
    }

    // Minimal 10px bottom reading footer: thin 1px progress bar at y=70 (clean 1px gap above & below)
    int pm = book_progress_permille(&s_doc);
    byok_gfx_hline(0, 70, BYOK_LCD_W, false);
    for (int x = 0; x < BYOK_LCD_W; x += 3) byok_gfx_pixel(x, 70, true); // dotted track
    int bar_w = (BYOK_LCD_W * pm) / 1000;
    if (bar_w > 0) byok_gfx_hline(0, 70, bar_w, true);

    char left_info[72];
    if (s_auto_sec > 0) {
        snprintf(left_info, sizeof(left_info), "C%d/%d P%d/%d  A%ds",
                 s_doc.cur_chapter + 1, s_doc.chapter_count,
                 s_cur_page + 1, s_page_cnt > 0 ? s_page_cnt : 1, s_auto_sec);
    } else {
        snprintf(left_info, sizeof(left_info), "C%d/%d P%d/%d",
                 s_doc.cur_chapter + 1, s_doc.chapter_count,
                 s_cur_page + 1, s_page_cnt > 0 ? s_page_cnt : 1);
    }
    byok_gfx_str4x6(4, 73, left_info, false);

    // Right side: percentage + compact battery
    int rx = 236;
    bool chg = (s_chg == BYOK_CHG_CHARGING);
    if (s_batt_pct >= 0) {
        char bb[12];
        snprintf(bb, sizeof(bb), "%d%%", s_batt_pct);
        int bw = (int)strlen(bb) * 4;
        rx -= bw;
        byok_gfx_str4x6(rx, 73, bb, false);
        rx -= 2;
    }
    rx -= 15;
    byok_gfx_icon_battery(rx, 72, s_batt_pct >= 0 ? s_batt_pct : (chg ? 60 : 0), chg);
    if (chg) rx -= 5;

    char pct_s[16];
    snprintf(pct_s, sizeof(pct_s), "%d.%d%%", pm / 10, pm % 10);
    int pw = (int)strlen(pct_s) * 4;
    rx -= (pw + 5);
    byok_gfx_str4x6(rx, 73, pct_s, false);

    if (s_menu_open) draw_read_menu_overlay();
    byok_lcd_flush();
}

static void render_toc(void) {
    byok_gfx_clear(true);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "CHAPTERS (%d)", s_doc.chapter_count);
    draw_top_strip(hdr);

    const int vis = 4;
    if (s_toc_sel < s_toc_scroll) s_toc_scroll = s_toc_sel;
    if (s_toc_sel >= s_toc_scroll + vis) s_toc_scroll = s_toc_sel - vis + 1;

    for (int row = 0; row < vis; row++) {
        int idx = s_toc_scroll + row;
        if (idx >= s_doc.chapter_count) break;
        int y = 13 + row * 14;
        bool sel = (idx == s_toc_sel);
        bool cur = (idx == s_doc.cur_chapter);

        if (sel) byok_gfx_fill_rect(2, y, 3, 12, true);
        if (cur) {
            byok_gfx_fill_rect(212, y + 2, 18, 8, true);
            byok_gfx_str4x6(214, y + 3, "NOW", true);
        }
        rdr_draw_utf8_ellip(sel ? 8 : 6, y, s_doc.chapters[idx].title, cur ? 208 : 232, RDR_FONT_COMPACT, false);
    }

    byok_gfx_scrollbar(236, 13, 54, s_doc.chapter_count, vis, s_toc_scroll);
    byok_gfx_hline(0, 69, BYOK_LCD_W, true);
    byok_gfx_str_ui_max(4, 72, "UP/DN:Pick   EXEC:Jump   PWR:Back", BYOK_LCD_W - 4, false);
    byok_lcd_flush();
}

static void render_current(void) {
    switch (s_ui) {
        case UI_SHELF: render_shelf(); break;
        case UI_READ:  render_read(); break;
        case UI_TOC:   render_toc(); break;
    }
}

// ---------- Page Turning & Book Switching ----------

static void show_loading_banner(const char *msg) {
    byok_gfx_fill_rect(0, 0, BYOK_LCD_W, 20, true);
    byok_gfx_str_ui_max(6, 7, msg, BYOK_LCD_W - 6, true);
    byok_lcd_flush();
}

static void open_selected_book(void) {
    if (!s_shelf || s_shelf_sel < 0 || s_shelf_sel >= s_shelf_cnt) return;
    const book_shelf_item_t *b = &s_shelf[s_shelf_sel];
    show_loading_banner("Opening book...");

    int saved_ch = 0;
    size_t saved_off = 0;
    book_state_load(b->filename, &saved_ch, &saved_off);

    if (!book_open(&s_doc, b->path, saved_ch, saved_off)) {
        byok_gfx_toast("OPEN FAILED", s_doc.err_msg[0] ? s_doc.err_msg : "Unsupported file", "Press any key");
        vTaskDelay(pdMS_TO_TICKS(1600));
        return;
    }
    rebuild_chapter_pages(s_doc.cur_offset);
    s_ui = UI_READ;
    s_menu_open = false;
    s_state_dirty = false;
    s_last_turn_ms = esp_timer_get_time() / 1000LL;
}

static void turn_page_next(void) {
    if (!s_doc.open) return;
    if (s_cur_page + 1 < s_page_cnt) {
        s_cur_page++;
        s_doc.cur_offset = s_pages[s_cur_page];
        s_state_dirty = true;
    } else if (s_doc.cur_chapter + 1 < s_doc.chapter_count) {
        show_loading_banner("Next chapter...");
        book_load_chapter(&s_doc, s_doc.cur_chapter + 1, 0);
        rebuild_chapter_pages(0);
        s_state_dirty = true;
        flush_bookmark_now();
    }
}

static void turn_page_prev(void) {
    if (!s_doc.open) return;
    if (s_cur_page > 0) {
        s_cur_page--;
        s_doc.cur_offset = s_pages[s_cur_page];
        s_state_dirty = true;
    } else if (s_doc.cur_chapter > 0) {
        show_loading_banner("Previous chapter...");
        book_load_chapter(&s_doc, s_doc.cur_chapter - 1, 0);
        rebuild_chapter_pages(0);
        if (s_page_cnt > 0) {
            s_cur_page = s_page_cnt - 1;
            s_doc.cur_offset = s_pages[s_cur_page];
        }
        s_state_dirty = true;
        flush_bookmark_now();
    }
}

static int next_auto_step(int cur) {
    for (int i = 0; i < 4; i++) {
        if (cur < AUTO_STEPS[i]) return AUTO_STEPS[i];
    }
    return AUTO_STEPS[0];
}

static void stop_and_exit(bool power_off) {
    flush_bookmark_now();
    book_close(&s_doc);
    cjk_font_deinit();
    free(s_pages);
    s_pages = NULL;
    free(s_shelf);
    s_shelf = NULL;
    byok_sd_unmount();
    if (power_off) byok_power_off();
    else byok_return_to_launcher();
}

void app_main(void) {
    byok_power_latch_on();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 50;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    prefs_load();
    byok_backlight_set(bl);

    byok_led_init();
    byok_led_set(BYOK_LED_BREATHE, 18, 12, 4); // Warm cozy reading lamp amber
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(s_dark_mode);
    byok_buttons_init();

    show_loading_banner("Loading CJK fonts & shelf...");
    byok_sd_mount();
    cjk_font_init();
    s_shelf = heap_caps_calloc(BOOK_MAX_LIST, sizeof(book_shelf_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_shelf) s_shelf = calloc(BOOK_MAX_LIST, sizeof(book_shelf_item_t));
    s_shelf_cnt = s_shelf ? book_scan_shelf(s_shelf, BOOK_MAX_LIST) : 0;

    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;
    s_last_save_ms = s_last_batt_ms;
    s_last_turn_ms = s_last_batt_ms;

    ESP_LOGI(TAG, "E-Book Reader ready (%d books, cjk10=%d cjk12=%d cjk16=%d)",
             s_shelf_cnt, cjk_font_has_size(10), cjk_font_has_size(12), cjk_font_has_size(16));
    render_current();

    for (;;) {
        bool dirty = false;
        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            s_last_turn_ms = esp_timer_get_time() / 1000LL;

            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                stop_and_exit(false);
            } else if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_LONG) {
                stop_and_exit(true);
            } else if (bev.id == BYOK_BTN_LIGHT && bev.kind == BYOK_BTN_EVT_PRESS) {
                byok_backlight_cycle();
                byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            } else if (s_ui == UI_SHELF) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    stop_and_exit(false);
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_shelf_cnt > 0) s_shelf_sel = (s_shelf_sel + s_shelf_cnt - 1) % s_shelf_cnt;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_shelf_cnt > 0) s_shelf_sel = (s_shelf_sel + 1) % s_shelf_cnt;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    open_selected_book();
                    dirty = true;
                }
            } else if (s_ui == UI_TOC) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_ui = UI_READ;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_doc.chapter_count > 0) s_toc_sel = (s_toc_sel + s_doc.chapter_count - 1) % s_doc.chapter_count;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    if (s_doc.chapter_count > 0) s_toc_sel = (s_toc_sel + 1) % s_doc.chapter_count;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    show_loading_banner("Jumping chapter...");
                    book_load_chapter(&s_doc, s_toc_sel, 0);
                    rebuild_chapter_pages(0);
                    s_state_dirty = true;
                    flush_bookmark_now();
                    s_ui = UI_READ;
                    dirty = true;
                }
            } else if (s_ui == UI_READ && s_menu_open) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_menu_open = false;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + MENU_ITEM_COUNT - 1) % MENU_ITEM_COUNT;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    s_menu_sel = (s_menu_sel + 1) % MENU_ITEM_COUNT;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    switch (s_menu_sel) {
                        case 0:
                            s_menu_open = false;
                            s_toc_sel = s_doc.cur_chapter;
                            s_toc_scroll = (s_toc_sel > 1) ? (s_toc_sel - 1) : 0;
                            s_ui = UI_TOC;
                            break;
                        case 1:
                            s_font = (rdr_font_mode_t)((s_font + 1) % RDR_FONT_COUNT);
                            rebuild_chapter_pages(s_doc.cur_offset);
                            prefs_save();
                            break;
                        case 2:
                            s_line_gap = (s_line_gap + 1) % (LINE_GAP_MAX + 1);
                            rebuild_chapter_pages(s_doc.cur_offset);
                            prefs_save();
                            break;
                        case 3:
                            s_dark_mode = !s_dark_mode;
                            byok_lcd_set_dark_mode(s_dark_mode);
                            prefs_save();
                            break;
                        case 4:
                            s_auto_sec = next_auto_step(s_auto_sec);
                            prefs_save();
                            break;
                        case 5:
                            flush_bookmark_now();
                            book_close(&s_doc);
                            s_menu_open = false;
                            s_ui = UI_SHELF;
                            break;
                        case 6:
                            stop_and_exit(false);
                            break;
                    }
                    dirty = true;
                }
            } else if (s_ui == UI_READ) {
                if (bev.id == BYOK_BTN_POWER && bev.kind == BYOK_BTN_EVT_PRESS) {
                    flush_bookmark_now();
                    book_close(&s_doc);
                    s_ui = UI_SHELF;
                    dirty = true;
                } else if (bev.id == BYOK_BTN_DOWN && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    turn_page_next();
                    dirty = true;
                } else if (bev.id == BYOK_BTN_UP && (bev.kind == BYOK_BTN_EVT_PRESS || bev.kind == BYOK_BTN_EVT_REPEAT)) {
                    turn_page_prev();
                    dirty = true;
                } else if (bev.id == BYOK_BTN_EXECUTE && bev.kind == BYOK_BTN_EVT_PRESS) {
                    s_menu_open = true;
                    dirty = true;
                }
            }
        }

        int64_t now_ms = esp_timer_get_time() / 1000LL;

        // Auto page-turn when enabled
        if (s_ui == UI_READ && !s_menu_open && s_auto_sec > 0 &&
            (now_ms - s_last_turn_ms) >= (int64_t)s_auto_sec * 1000LL) {
            s_last_turn_ms = now_ms;
            turn_page_next();
            dirty = true;
        }

        // Persist bookmark lazily every 5s after page turns (minimizes SD writes!)
        if (s_state_dirty && (now_ms - s_last_save_ms) >= 5000) {
            flush_bookmark_now();
        }

        if ((now_ms - s_last_batt_ms) >= 15000) {
            s_last_batt_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            dirty = true;
        }

        if (dirty) render_current();
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
