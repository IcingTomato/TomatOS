// TomatOS Paper E-Book Reader (07_Ebook_Reader.bin) — Flagship 480x800 / 800x480 220-PPI E-Ink App
// Supports EPUB (native ZIP + ROM tinfl DEFLATE), MOBI/PRC (PalmDOC LZ77), and TXT/MD
// with full Simplified & Traditional Chinese + Georgia Serif Latin (16/20/24/28px BFNT font packs).
//
// Touch-First Kindle-Style Controls:
//  - Bookshelf: Tap book to read, swipe up/down or tap PREV/NEXT to page, bottom EXIT -> TomatOS
//  - Reading:   Tap right 60% or swipe left = Next Page; tap left 25% or swipe right = Prev Page;
//               tap center strip (or top bar) = Quick Settings Sheet (Chapters, Font 16..28px,
//               Line Spacing, Portrait/Landscape 800x480, Light, Theme, Full Refresh, Shelf, TomatOS)
//  - Side Keys: KEY1 = Prev Page, KEY2 = Next Page, KEY1 long = Menu, KEY2 long = Back,
//               KEY1 + KEY2 hold = Return to TomatOS Launcher immediately!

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

#define NVS_NS           "m5p_rdr"
#define MAX_LINES_PAGE   48
#define MAX_PAGE_STARTS  8192
#define MENU_ITEM_COUNT  9
#define LINE_GAP_MAX     10  // +0px .. +10px extra line spacing (2px steps)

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
} line_span_t;

static const char *FONT_NAMES[RDR_FONT_COUNT] = {"16px Compact", "20px Songti", "24px Medium", "28px Large"};

static book_shelf_item_t  *s_shelf        = NULL;
static int                 s_shelf_cnt    = 0;
static int                 s_shelf_sel    = 0;
static int                 s_shelf_scroll = 0;

static book_doc_t          s_doc;
static rdr_ui_t            s_ui           = UI_SHELF;
static rdr_font_mode_t     s_font         = RDR_FONT_20;
static int                 s_line_gap     = 2;
static bool                s_dark_mode    = false;
static bool                s_landscape    = false;

static bool                s_menu_open    = false;
static int                 s_menu_sel     = 0;
static int                 s_toc_sel      = 0;
static int                 s_toc_scroll   = 0;

static uint32_t           *s_pages        = NULL;
static int                 s_page_cnt     = 0;
static int                 s_cur_page     = 0;

static bool                s_state_dirty  = false;
static int64_t             s_last_save_ms = 0;
static int                 s_batt_pct     = -1;
static byok_charge_state_t s_chg          = BYOK_CHG_DISCHARGE;
static int64_t             s_last_batt_ms = 0;

// Dynamic reading viewport margins for Portrait (480x800) & Landscape (800x480)
static inline int read_x0(void) { return s_landscape ? 36 : 24; }
static inline int read_x1(void) { return BYOK_LCD_W - (s_landscape ? 36 : 24); }
static inline int read_y0(void) { return 46; }
static inline int read_y1(void) { return BYOK_LCD_H - 44; }
static inline int shelf_row_h(void) { return 64; }
static inline int shelf_vis_rows(void) { return (BYOK_LCD_H - 160) / shelf_row_h(); }

static void prefs_load(void) {
    s_dark_mode = byok_settings_load_dark_mode();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t fm = 1, lg = 2, ls = 0;
    if (nvs_get_u8(h, "font", &fm) == ESP_OK && fm < RDR_FONT_COUNT) s_font = (rdr_font_mode_t)fm;
    if (nvs_get_u8(h, "lgap", &lg) == ESP_OK && lg <= LINE_GAP_MAX) s_line_gap = (int)lg;
    if (nvs_get_u8(h, "land", &ls) == ESP_OK) s_landscape = (ls != 0);
    nvs_close(h);
}

static void prefs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "font", (uint8_t)s_font);
        nvs_set_u8(h, "lgap", (uint8_t)s_line_gap);
        nvs_set_u8(h, "land", s_landscape ? 1 : 0);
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

// ---------- Mixed CJK + English Word-Wrap Pagination Engine ----------

static bool is_ascii_word_char(uint32_t cp) {
    return (cp >= '0' && cp <= '9') ||
           (cp >= 'A' && cp <= 'Z') ||
           (cp >= 'a' && cp <= 'z') ||
           cp == '\'' || cp == '-' ||
           cp == '"' || cp == '(' || cp == '[' ||
           cp == 0x2018 || cp == 0x2019 || cp == 0x201C;
}

static size_t layout_page(const char *buf, size_t len, size_t start_off,
                          rdr_font_mode_t mode, line_span_t *out_lines, int *out_n) {
    int base_lh = rdr_line_height(mode);
    int step    = base_lh + s_line_gap;
    int fit_h   = rdr_glyph_height(mode);
    int x0 = read_x0(), x1 = read_x1(), y0 = read_y0(), y1 = read_y1();
    int max_w = x1 - x0;

    const char *base = buf;
    const char *end  = buf + len;
    const char *p    = buf + start_off;
    int nlines = 0;
    int cur_y  = y0;

    while (p < end && (*p == '\n' || *p == '\r')) p++;

    while (p < end && nlines < MAX_LINES_PAGE && (cur_y + fit_h) <= y1) {
        while (p < end && *p == ' ') p++;
        if (p >= end) break;
        if (*p == '\n') {
            int bh = (base_lh / 2) + (s_line_gap / 2);
            if (bh < 8) bh = 8;
            if (cur_y + bh > y1) break;
            if (out_lines) out_lines[nlines] = (line_span_t){(size_t)(p - base), (size_t)(p - base), cur_y, bh};
            cur_y += bh;
            nlines++;
            p++;
            continue;
        }

        const char *lstart = p;
        const char *last_break = NULL;
        const char *lend = p;
        int w = 0;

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
            w += cw;
            if (cp == ' ' || !is_ascii_word_char(cp)) {
                last_break = p;
            }
        }
        lend = p;

    finish_line:;
        if (out_lines) out_lines[nlines] = (line_span_t){(size_t)(lstart - base), (size_t)(lend - base), cur_y, step};
        cur_y += step;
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

    for (int i = 0; i < s_page_cnt; i++) {
        if (s_pages[i] <= anchor_offset) s_cur_page = i;
        else break;
    }
    if (s_page_cnt > 0) s_doc.cur_offset = s_pages[s_cur_page];
}

// ---------- UI Drawing Helpers ----------

static void draw_bottom_dock(const char *b0, const char *b1, const char *b2, const char *b3) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int y0 = sh - 58;
    byok_gfx_fill_rect(0, y0, sw, 58, false);
    byok_gfx_fill_rect(0, y0, sw, 2, true);
    const char *lbl[4] = {b0, b1, b2, b3};
    int n = 0;
    for (int i = 0; i < 4; i++) if (lbl[i] && lbl[i][0]) n++;
    if (!n) return;
    int seg = sw / n, idx = 0;
    for (int i = 0; i < 4; i++) {
        if (!lbl[i] || !lbl[i][0]) continue;
        int x0 = idx * seg;
        if (idx > 0) byok_gfx_vline(x0, y0 + 12, 34, true);
        int tw = byok_gfx_ui_width_s(lbl[i], 2);
        int tx = x0 + (seg - tw) / 2;
        if (tx < x0 + 4) tx = x0 + 4;
        byok_gfx_str_ui_s_max(tx, y0 + 23, lbl[i], x0 + seg - 4, 2, false);
        idx++;
    }
}

static void draw_header_bar(const char *title, bool show_back) {
    int sw = BYOK_LCD_W;
    byok_gfx_fill_rect(0, 0, sw, 92, false);
    byok_gfx_draw_status_icons_2x(sw - 16, 12, false, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    byok_gfx_str_ui_s(20, 14, "TOMATOS READER", 2, false);

    int tx = 20;
    if (show_back) {
        byok_gfx_line(34, 52, 22, 64, true);
        byok_gfx_line(35, 52, 23, 64, true);
        byok_gfx_line(22, 64, 34, 76, true);
        byok_gfx_line(23, 64, 35, 76, true);
        byok_gfx_fill_rect(24, 63, 22, 3, true);
        tx = 60;
    }
    byok_gfx_str7x12_s_max(tx, 50, title, sw - 20, 2, false);
    byok_gfx_hline(20, 90, sw - 40, true);
}

static void render_shelf(void) {
    byok_gfx_clear(true);
    int sw = BYOK_LCD_W;
    int vis = shelf_vis_rows();
    int rh = shelf_row_h();

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "Bookshelf (%d)", s_shelf_cnt);
    draw_header_bar(hdr, true);

    if (s_shelf_cnt == 0) {
        byok_gfx_round_rect(24, 140, sw - 48, 220, 8, true);
        byok_gfx_str7x12_s(44, 174, "No books in /books/", 2, false);
        byok_gfx_str_ui_s(44, 224, "COPY .EPUB / .MOBI / .TXT TO", 2, false);
        byok_gfx_str_ui_s(44, 254, "/SDCARD/BOOKS/ VIA DISK OR WI-FI", 2, false);
    } else {
        if (s_shelf_sel < s_shelf_scroll) s_shelf_scroll = s_shelf_sel;
        if (s_shelf_sel >= s_shelf_scroll + vis) s_shelf_scroll = s_shelf_sel - vis + 1;

        for (int row = 0; row < vis; row++) {
            int idx = s_shelf_scroll + row;
            if (idx >= s_shelf_cnt) break;
            const book_shelf_item_t *b = &s_shelf[idx];
            int y = 98 + row * rh;
            bool sel = (idx == s_shelf_sel);

            if (sel) byok_gfx_fill_rect(12, y + 8, 6, rh - 16, true);

            const char *ftag = book_fmt_tag(b->fmt);
            int bw = byok_gfx_ui_width_s(ftag, 2);
            int bx = sw - 26 - bw;
            if (sel) {
                byok_gfx_fill_rect(bx - 10, y + 18, bw + 20, 26, true);
                byok_gfx_str_ui_s(bx, y + 25, ftag, 2, true);
            } else {
                byok_gfx_rect(bx - 10, y + 18, bw + 20, 26, true);
                byok_gfx_str_ui_s(bx, y + 25, ftag, 2, false);
            }

            rdr_draw_utf8_ellip(sel ? 28 : 22, y + (rh - rdr_glyph_height(RDR_FONT_20)) / 2,
                                b->display_name, bx - 18, RDR_FONT_20, false);

            for (int px = 22; px < sw - 22; px += 4) byok_gfx_pixel(px, y + rh - 1, true);
        }
        byok_gfx_scrollbar(sw - 10, 102, vis * rh - 8, s_shelf_cnt, vis, s_shelf_scroll);
    }

    draw_bottom_dock("PREV", "NEXT", s_landscape ? "PORTRAIT" : "LANDSCAPE", "TOMATOS");
    byok_lcd_flush();
}

static void draw_read_menu_overlay(void) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int mw = s_landscape ? 460 : 416;
    int rh = s_landscape ? 42 : 58;
    int mh = MENU_ITEM_COUNT * rh + 24;
    int mx = (sw - mw) / 2;
    int my = (sh - mh) / 2;

    byok_gfx_fill_rect(mx + 6, my + 6, mw, mh, true);
    byok_gfx_fill_rect(mx, my, mw, mh, false);
    byok_gfx_round_rect(mx, my, mw, mh, 8, true);
    byok_gfx_round_rect(mx + 2, my + 2, mw - 4, mh - 4, 7, true);

    char items[MENU_ITEM_COUNT][56];
    snprintf(items[0], sizeof(items[0]), "CHAPTERS (%d / %d)", s_doc.cur_chapter + 1, s_doc.chapter_count);
    snprintf(items[1], sizeof(items[1]), "FONT:  %s", FONT_NAMES[s_font]);
    snprintf(items[2], sizeof(items[2]), "LINE SPACING:  +%d PX", s_line_gap);
    snprintf(items[3], sizeof(items[3]), "ORIENTATION:  %s", s_landscape ? "LANDSCAPE 800X480" : "PORTRAIT 480X800");
    snprintf(items[4], sizeof(items[4]), "FRONTLIGHT:  %d%%", byok_backlight_get());
    snprintf(items[5], sizeof(items[5]), "THEME:  %s", s_dark_mode ? "DARK E-INK" : "WHITE PAPER");
    snprintf(items[6], sizeof(items[6]), "FULL SCREEN REFRESH");
    snprintf(items[7], sizeof(items[7]), "BACK TO BOOKSHELF");
    snprintf(items[8], sizeof(items[8]), "RETURN TO TOMATOS");

    for (int i = 0; i < MENU_ITEM_COUNT; i++) {
        int y = my + 12 + i * rh;
        bool sel = (i == s_menu_sel);
        if (sel) {
            byok_gfx_fill_round_rect(mx + 12, y + 4, mw - 24, rh - 8, 4, true);
            byok_gfx_str_ui_s_max(mx + 24, y + (rh - 12) / 2, items[i], mx + mw - 20, 2, true);
        } else {
            byok_gfx_str_ui_s_max(mx + 24, y + (rh - 12) / 2, items[i], mx + mw - 20, 2, false);
        }
        if (i < MENU_ITEM_COUNT - 1) {
            for (int px = mx + 20; px < mx + mw - 20; px += 4) byok_gfx_pixel(px, y + rh - 1, true);
        }
    }
}

static void render_read(void) {
    byok_gfx_clear(true);
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int x0 = read_x0(), x1 = read_x1();

    // Subtle paper running header (book title + battery)
    if (s_doc.open && s_doc.title[0]) {
        rdr_draw_utf8_ellip(x0, 12, s_doc.title, sw - 120, RDR_FONT_16, false);
    }
    byok_gfx_draw_status_icons_2x(sw - 16, 12, false, false, s_batt_pct, s_chg == BYOK_CHG_CHARGING);
    for (int px = x0; px < x1; px += 4) byok_gfx_pixel(px, 36, true);

    if (s_doc.open && s_doc.text_buf) {
        line_span_t lines[MAX_LINES_PAGE];
        int nlines = 0;
        layout_page(s_doc.text_buf, s_doc.text_len, s_doc.cur_offset, s_font, lines, &nlines);

        for (int i = 0; i < nlines; i++) {
            int y = lines[i].y;
            const char *p   = s_doc.text_buf + lines[i].start;
            const char *end = s_doc.text_buf + lines[i].end;
            int cx = x0;
            while (p < end) {
                uint32_t cp = utf8_next(&p, end);
                if (cp == 0 || cp == '\n' || cp == '\r') break;
                int adv = rdr_char_width(cp, s_font);
                if (cx + adv > x1) break;
                rdr_draw_cp(cx, y, cp, s_font, false);
                cx += adv;
            }
        }
    }

    // Minimalist book footer: 2px progress bar + chapter/page/percentage
    int pm = book_progress_permille(&s_doc);
    int fy = sh - 36;
    for (int x = x0; x < x1; x += 4) byok_gfx_pixel(x, fy, true);
    int bw = ((x1 - x0) * pm) / 1000;
    if (bw > 0) byok_gfx_fill_rect(x0, fy - 1, bw, 3, true);

    char left[48], right[32];
    snprintf(left, sizeof(left), "CH %d/%d  P %d/%d",
             s_doc.cur_chapter + 1, s_doc.chapter_count,
             s_cur_page + 1, s_page_cnt > 0 ? s_page_cnt : 1);
    snprintf(right, sizeof(right), "%d.%d%%", pm / 10, pm % 10);
    byok_gfx_str_ui_s(x0, fy + 10, left, 2, false);
    int rw = byok_gfx_ui_width_s(right, 2);
    byok_gfx_str_ui_s(x1 - rw, fy + 10, right, 2, false);

    if (s_menu_open) draw_read_menu_overlay();
    byok_lcd_flush();
}

static void render_toc(void) {
    byok_gfx_clear(true);
    int sw = BYOK_LCD_W;
    int vis = shelf_vis_rows();
    int rh = shelf_row_h();

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "Chapters (%d)", s_doc.chapter_count);
    draw_header_bar(hdr, true);

    if (s_toc_sel < s_toc_scroll) s_toc_scroll = s_toc_sel;
    if (s_toc_sel >= s_toc_scroll + vis) s_toc_scroll = s_toc_sel - vis + 1;

    for (int row = 0; row < vis; row++) {
        int idx = s_toc_scroll + row;
        if (idx >= s_doc.chapter_count) break;
        int y = 98 + row * rh;
        bool sel = (idx == s_toc_sel);
        bool cur = (idx == s_doc.cur_chapter);

        if (sel) byok_gfx_fill_rect(12, y + 8, 6, rh - 16, true);
        int max_x = sw - 26;
        if (cur) {
            int bx = sw - 86;
            byok_gfx_fill_rect(bx, y + 18, 60, 26, true);
            byok_gfx_str_ui_s(bx + 12, y + 25, "NOW", 2, true);
            max_x = bx - 12;
        }
        rdr_draw_utf8_ellip(sel ? 28 : 22, y + (rh - rdr_glyph_height(RDR_FONT_20)) / 2,
                            s_doc.chapters[idx].title, max_x, RDR_FONT_20, false);
        for (int px = 22; px < sw - 22; px += 4) byok_gfx_pixel(px, y + rh - 1, true);
    }

    byok_gfx_scrollbar(sw - 10, 102, vis * rh - 8, s_doc.chapter_count, vis, s_toc_scroll);
    draw_bottom_dock("PREV", "NEXT", "BACK", NULL);
    byok_lcd_flush();
}

static void render_current(void) {
    switch (s_ui) {
        case UI_SHELF: render_shelf(); break;
        case UI_READ:  render_read(); break;
        case UI_TOC:   render_toc(); break;
    }
}

// ---------- Actions ----------

static void rdr_toast_utf8(const char *title, const char *line1, const char *line2) {
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    int w = sw - 64;
    if (w > 416) w = 416;
    int h = 152;
    int x = (sw - w) / 2;
    int y = (sh - h) / 2;

    byok_gfx_fill_rect(x + 6, y + 6, w, h, true);
    byok_gfx_fill_rect(x, y, w, h, false);
    byok_gfx_rect(x, y, w, h, true);
    byok_gfx_rect(x + 1, y + 1, w - 2, h - 2, true);

    byok_gfx_fill_rect(x + 2, y + 2, w - 4, 38, true);
    if (title) byok_gfx_str_ui_s_max(x + 18, y + 15, title, x + w - 18, 2, true);
    if (line1 && line1[0]) rdr_draw_utf8_ellip(x + 18, y + 58, line1, x + w - 18, RDR_FONT_20, false);
    if (line2 && line2[0]) rdr_draw_utf8_ellip(x + 18, y + 102, line2, x + w - 18, RDR_FONT_16, false);
    byok_lcd_flush();
}

static void open_book_idx(int idx) {
    if (!s_shelf || idx < 0 || idx >= s_shelf_cnt) return;
    s_shelf_sel = idx;
    const book_shelf_item_t *b = &s_shelf[idx];
    rdr_toast_utf8("OPENING BOOK", b->display_name, "Parsing chapters...");

    int saved_ch = 0;
    size_t saved_off = 0;
    book_state_load(b->filename, &saved_ch, &saved_off);

    if (!book_open(&s_doc, b->path, saved_ch, saved_off)) {
        rdr_toast_utf8("OPEN FAILED", s_doc.err_msg[0] ? s_doc.err_msg : "Unsupported file", "");
        vTaskDelay(pdMS_TO_TICKS(1600));
        return;
    }
    rebuild_chapter_pages(s_doc.cur_offset);
    s_ui = UI_READ;
    s_menu_open = false;
    s_state_dirty = false;
}

static void turn_page_next(void) {
    if (!s_doc.open) return;
    if (s_cur_page + 1 < s_page_cnt) {
        s_cur_page++;
        s_doc.cur_offset = s_pages[s_cur_page];
        s_state_dirty = true;
    } else if (s_doc.cur_chapter + 1 < s_doc.chapter_count) {
        byok_gfx_toast("NEXT CHAPTER", "Loading...", "");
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
        byok_gfx_toast("PREVIOUS CHAPTER", "Loading...", "");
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

static void exec_menu_item(int idx) {
    switch (idx) {
        case 0: // Chapters
            s_menu_open = false;
            s_toc_sel = s_doc.cur_chapter;
            s_toc_scroll = (s_toc_sel > 2) ? (s_toc_sel - 2) : 0;
            s_ui = UI_TOC;
            break;
        case 1: // Font size
            s_font = (rdr_font_mode_t)((s_font + 1) % RDR_FONT_COUNT);
            rebuild_chapter_pages(s_doc.cur_offset);
            prefs_save();
            break;
        case 2: // Line spacing
            s_line_gap = (s_line_gap + 2) % (LINE_GAP_MAX + 2);
            rebuild_chapter_pages(s_doc.cur_offset);
            prefs_save();
            break;
        case 3: // Portrait / Landscape 800x480 rotation
            s_landscape = !s_landscape;
            m5p_lcd_set_landscape(s_landscape);
            rebuild_chapter_pages(s_doc.cur_offset);
            prefs_save();
            s_menu_open = false;
            render_current();
            m5p_lcd_flush_full();
            break;
        case 4: // Frontlight
            byok_backlight_cycle();
            byok_settings_save(byok_backlight_get(), byok_lcd_get_contrast());
            break;
        case 5: // Theme
            s_dark_mode = !s_dark_mode;
            byok_lcd_set_dark_mode(s_dark_mode);
            prefs_save();
            break;
        case 6: // Full screen clean refresh
            s_menu_open = false;
            render_current();
            m5p_lcd_flush_full();
            break;
        case 7: // Bookshelf
            flush_bookmark_now();
            book_close(&s_doc);
            s_menu_open = false;
            s_ui = UI_SHELF;
            break;
        case 8: // TomatOS
            stop_and_exit(false);
            break;
    }
}

static bool handle_touch(const m5p_touch_event_t *tev) {
    if (!tev || tev->kind == M5P_TOUCH_NONE) return false;
    int x = tev->x, y = tev->y;
    int sw = BYOK_LCD_W, sh = BYOK_LCD_H;
    bool is_tap = (tev->kind == M5P_TOUCH_TAP);

    if (s_ui == UI_SHELF) {
        int vis = shelf_vis_rows(), rh = shelf_row_h();
        if (is_tap && x < 72 && y >= 36 && y < 92) { stop_and_exit(false); return true; }
        if (tev->kind == M5P_TOUCH_SWIPE_UP && s_shelf_scroll + vis < s_shelf_cnt) {
            s_shelf_scroll += vis; s_shelf_sel = s_shelf_scroll; return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_DOWN && s_shelf_scroll > 0) {
            s_shelf_scroll -= vis; if (s_shelf_scroll < 0) s_shelf_scroll = 0; s_shelf_sel = s_shelf_scroll; return true;
        }
        if (is_tap && y >= sh - 58) {
            int slot = (x * 4) / sw;
            if (slot == 0 && s_shelf_scroll > 0) {
                s_shelf_scroll -= vis; if (s_shelf_scroll < 0) s_shelf_scroll = 0; s_shelf_sel = s_shelf_scroll;
            } else if (slot == 1 && s_shelf_scroll + vis < s_shelf_cnt) {
                s_shelf_scroll += vis; s_shelf_sel = s_shelf_scroll;
            } else if (slot == 2) {
                s_landscape = !s_landscape;
                m5p_lcd_set_landscape(s_landscape);
                prefs_save();
                render_current();
                m5p_lcd_flush_full();
                return false;
            } else if (slot == 3) {
                stop_and_exit(false);
            }
            return true;
        }
        if (is_tap && y >= 98 && y < 98 + vis * rh) {
            int idx = s_shelf_scroll + (y - 98) / rh;
            if (idx >= 0 && idx < s_shelf_cnt) {
                open_book_idx(idx);
                return true;
            }
        }
        return false;
    }

    if (s_ui == UI_TOC) {
        int vis = shelf_vis_rows(), rh = shelf_row_h();
        if ((is_tap && x < 72 && y >= 36 && y < 92) || tev->kind == M5P_TOUCH_SWIPE_RIGHT) {
            s_ui = UI_READ; return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_UP && s_toc_scroll + vis < s_doc.chapter_count) {
            s_toc_scroll += vis; s_toc_sel = s_toc_scroll; return true;
        }
        if (tev->kind == M5P_TOUCH_SWIPE_DOWN && s_toc_scroll > 0) {
            s_toc_scroll -= vis; if (s_toc_scroll < 0) s_toc_scroll = 0; s_toc_sel = s_toc_scroll; return true;
        }
        if (is_tap && y >= sh - 58) {
            int slot = (x * 3) / sw;
            if (slot == 0 && s_toc_scroll > 0) {
                s_toc_scroll -= vis; if (s_toc_scroll < 0) s_toc_scroll = 0; s_toc_sel = s_toc_scroll;
            } else if (slot == 1 && s_toc_scroll + vis < s_doc.chapter_count) {
                s_toc_scroll += vis; s_toc_sel = s_toc_scroll;
            } else if (slot == 2) {
                s_ui = UI_READ;
            }
            return true;
        }
        if (is_tap && y >= 98 && y < 98 + vis * rh) {
            int idx = s_toc_scroll + (y - 98) / rh;
            if (idx >= 0 && idx < s_doc.chapter_count) {
                rdr_toast_utf8("JUMPING", s_doc.chapters[idx].title, "");
                book_load_chapter(&s_doc, idx, 0);
                rebuild_chapter_pages(0);
                s_state_dirty = true;
                flush_bookmark_now();
                s_ui = UI_READ;
                return true;
            }
        }
        return false;
    }

    // UI_READ
    if (s_menu_open) {
        if (!is_tap) { s_menu_open = false; return true; }
        int mw = s_landscape ? 460 : 416;
        int rh = s_landscape ? 42 : 58;
        int mh = MENU_ITEM_COUNT * rh + 24;
        int mx = (sw - mw) / 2;
        int my = (sh - mh) / 2;
        if (x >= mx && x <= mx + mw && y >= my + 12 && y < my + 12 + MENU_ITEM_COUNT * rh) {
            int idx = (y - (my + 12)) / rh;
            s_menu_sel = idx;
            exec_menu_item(idx);
            return true;
        }
        s_menu_open = false;
        return true;
    }

    // Kindle-style reading gestures & tap zones
    if (tev->kind == M5P_TOUCH_SWIPE_LEFT || tev->kind == M5P_TOUCH_SWIPE_UP) {
        turn_page_next();
        return true;
    }
    if (tev->kind == M5P_TOUCH_SWIPE_RIGHT || tev->kind == M5P_TOUCH_SWIPE_DOWN) {
        turn_page_prev();
        return true;
    }
    if (is_tap || tev->kind == M5P_TOUCH_LONG) {
        // Center tap or top bar -> Quick Menu
        if (y < 76 || (x >= sw * 28 / 100 && x <= sw * 66 / 100 && y >= sh * 25 / 100 && y <= sh * 75 / 100)) {
            s_menu_open = true;
            return true;
        }
        if (x < sw * 35 / 100) turn_page_prev();
        else                   turn_page_next();
        return true;
    }
    return false;
}

void app_main(void) {
    byok_power_latch_on();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    int bl = 20;
    uint8_t ct = BYOK_LCD_DEFAULT_CONTRAST;
    byok_settings_load(&bl, &ct);
    prefs_load();
    byok_backlight_set(bl);

    byok_led_init();
    byok_lcd_init();
    byok_lcd_set_bias(byok_settings_load_bias());
    byok_lcd_set_contrast(ct);
    byok_lcd_set_dark_mode(s_dark_mode);
    m5p_lcd_set_landscape(s_landscape);
    byok_buttons_init();
    m5p_touch_init();

    byok_gfx_toast("TOMATOS READER", "Mounting MicroSD & Fonts...", "");
    byok_sd_mount();
    cjk_font_init();
    s_shelf = heap_caps_calloc(BOOK_MAX_LIST, sizeof(book_shelf_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_shelf) s_shelf = calloc(BOOK_MAX_LIST, sizeof(book_shelf_item_t));
    s_shelf_cnt = s_shelf ? book_scan_shelf(s_shelf, BOOK_MAX_LIST) : 0;

    s_batt_pct = byok_power_battery_pct();
    s_chg = byok_power_charge_state();
    s_last_batt_ms = esp_timer_get_time() / 1000LL;
    s_last_save_ms = s_last_batt_ms;

    ESP_LOGI(TAG, "Paper E-Book Reader ready (%d books, cjk16=%d 20=%d 24=%d 28=%d)",
             s_shelf_cnt, cjk_font_has_size(16), cjk_font_has_size(20),
             cjk_font_has_size(24), cjk_font_has_size(28));
    render_current();

    int last_batt_disp = s_batt_pct;
    for (;;) {
        bool dirty = false;

        m5p_touch_event_t tev;
        while (m5p_touch_poll(&tev, 0)) {
            if (handle_touch(&tev)) dirty = true;
        }

        byok_btn_event_t bev;
        while (byok_buttons_poll(&bev, 0)) {
            if (bev.kind == BYOK_BTN_EVT_COMBO_LAUNCHER) {
                stop_and_exit(false);
            } else if (s_ui == UI_SHELF) {
                if (bev.id == BYOK_BTN_POWER) stop_and_exit(false);
                else if (bev.id == BYOK_BTN_UP && s_shelf_cnt > 0) { s_shelf_sel = (s_shelf_sel + s_shelf_cnt - 1) % s_shelf_cnt; dirty = true; }
                else if (bev.id == BYOK_BTN_DOWN && s_shelf_cnt > 0) { s_shelf_sel = (s_shelf_sel + 1) % s_shelf_cnt; dirty = true; }
                else if (bev.id == BYOK_BTN_EXECUTE) { open_book_idx(s_shelf_sel); dirty = true; }
            } else if (s_ui == UI_TOC) {
                if (bev.id == BYOK_BTN_POWER) { s_ui = UI_READ; dirty = true; }
                else if (bev.id == BYOK_BTN_UP && s_doc.chapter_count > 0) { s_toc_sel = (s_toc_sel + s_doc.chapter_count - 1) % s_doc.chapter_count; dirty = true; }
                else if (bev.id == BYOK_BTN_DOWN && s_doc.chapter_count > 0) { s_toc_sel = (s_toc_sel + 1) % s_doc.chapter_count; dirty = true; }
                else if (bev.id == BYOK_BTN_EXECUTE) {
                    book_load_chapter(&s_doc, s_toc_sel, 0);
                    rebuild_chapter_pages(0);
                    s_state_dirty = true;
                    flush_bookmark_now();
                    s_ui = UI_READ;
                    dirty = true;
                }
            } else if (s_ui == UI_READ && s_menu_open) {
                if (bev.id == BYOK_BTN_POWER) { s_menu_open = false; dirty = true; }
                else if (bev.id == BYOK_BTN_UP) { s_menu_sel = (s_menu_sel + MENU_ITEM_COUNT - 1) % MENU_ITEM_COUNT; dirty = true; }
                else if (bev.id == BYOK_BTN_DOWN) { s_menu_sel = (s_menu_sel + 1) % MENU_ITEM_COUNT; dirty = true; }
                else if (bev.id == BYOK_BTN_EXECUTE) { exec_menu_item(s_menu_sel); dirty = true; }
            } else if (s_ui == UI_READ) {
                if (bev.id == BYOK_BTN_UP) { turn_page_prev(); dirty = true; }
                else if (bev.id == BYOK_BTN_DOWN) { turn_page_next(); dirty = true; }
                else if (bev.id == BYOK_BTN_EXECUTE) { s_menu_open = true; dirty = true; }
                else if (bev.id == BYOK_BTN_POWER) {
                    flush_bookmark_now();
                    book_close(&s_doc);
                    s_ui = UI_SHELF;
                    dirty = true;
                }
            }
        }

        int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (s_state_dirty && (now_ms - s_last_save_ms) >= 5000) {
            flush_bookmark_now();
        }
        if (!dirty && (now_ms - s_last_batt_ms) >= 60000) {
            s_last_batt_ms = now_ms;
            s_batt_pct = byok_power_battery_pct();
            s_chg = byok_power_charge_state();
            if (abs(s_batt_pct - last_batt_disp) >= 3) dirty = true;
        }

        if (dirty) {
            render_current();
            last_batt_disp = s_batt_pct;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
