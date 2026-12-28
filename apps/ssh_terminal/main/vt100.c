#include "vt100.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "byok_bsp.h"
#include "esp_heap_caps.h"

static inline vt_cell_t blank_cell(void) {
    vt_cell_t c = {' ', 0};
    return c;
}

static void clear_row(vt100_t *vt, int r) {
    if (r < 0 || r >= VT_MAX_ROWS) return;
    for (int c = 0; c < VT_MAX_COLS; c++) vt->grid[r][c] = blank_cell();
}

static void clear_screen(vt100_t *vt) {
    for (int r = 0; r < VT_MAX_ROWS; r++) clear_row(vt, r);
}

static void push_history_row(vt100_t *vt, const vt_cell_t *row) {
    if (!vt->history || vt->in_alt_screen) return;
    memcpy(&vt->history[vt->hist_head * VT_MAX_COLS], row, VT_MAX_COLS * sizeof(vt_cell_t));
    vt->hist_head = (vt->hist_head + 1) % VT_SCROLLBACK_LINES;
    if (vt->hist_count < VT_SCROLLBACK_LINES) vt->hist_count++;
    if (vt->view_offset > 0 && vt->view_offset < vt->hist_count) {
        vt->view_offset++;
    }
}

static void scroll_up(vt100_t *vt, int top, int bot, int lines) {
    if (lines <= 0 || top >= bot) return;
    if (lines > bot - top + 1) lines = bot - top + 1;
    for (int k = 0; k < lines; k++) {
        if (top == 0 && bot == vt->rows - 1) {
            push_history_row(vt, vt->grid[0]);
        }
        for (int r = top; r < bot; r++) {
            memcpy(vt->grid[r], vt->grid[r + 1], VT_MAX_COLS * sizeof(vt_cell_t));
        }
        clear_row(vt, bot);
    }
}

static void scroll_down(vt100_t *vt, int top, int bot, int lines) {
    if (lines <= 0 || top >= bot) return;
    if (lines > bot - top + 1) lines = bot - top + 1;
    for (int k = 0; k < lines; k++) {
        for (int r = bot; r > top; r--) {
            memcpy(vt->grid[r], vt->grid[r - 1], VT_MAX_COLS * sizeof(vt_cell_t));
        }
        clear_row(vt, top);
    }
}

static void clamp_cursor(vt100_t *vt) {
    if (vt->cx < 0) vt->cx = 0;
    if (vt->cx >= vt->cols) vt->cx = vt->cols - 1;
    if (vt->cy < 0) vt->cy = 0;
    if (vt->cy >= vt->rows) vt->cy = vt->rows - 1;
}

static void newline(vt100_t *vt) {
    vt->pending_wrap = false;
    if (vt->cy == vt->scroll_bot) {
        scroll_up(vt, vt->scroll_top, vt->scroll_bot, 1);
    } else if (vt->cy < vt->rows - 1) {
        vt->cy++;
    }
}

static void put_printable(vt100_t *vt, char ch) {
    if (vt->pending_wrap) {
        vt->cx = 0;
        newline(vt);
    }
    vt->grid[vt->cy][vt->cx].ch = ch;
    vt->grid[vt->cy][vt->cx].attr = vt->cur_attr;
    if (vt->cx >= vt->cols - 1) {
        vt->pending_wrap = true;
    } else {
        vt->cx++;
    }
}

static int csi_p(const vt100_t *vt, int idx, int def) {
    if (idx >= vt->nparams) return def;
    return vt->params[idx] == 0 ? def : vt->params[idx];
}

static void handle_csi(vt100_t *vt, uint8_t cmd) {
    if (vt->has_cur_param && vt->nparams < 8) {
        vt->params[vt->nparams++] = vt->cur_param;
    }

    if (vt->csi_priv) {
        int p0 = (vt->nparams > 0) ? vt->params[0] : 0;
        if (cmd == 'h') {
            if (p0 == 25) vt->cursor_visible = true;
            else if (p0 == 1049 || p0 == 47 || p0 == 1047) {
                if (!vt->in_alt_screen) {
                    memcpy(vt->alt_grid, vt->grid, sizeof(vt->grid));
                    vt->alt_saved_cx = vt->cx;
                    vt->alt_saved_cy = vt->cy;
                    vt->in_alt_screen = true;
                    clear_screen(vt);
                    vt->cx = vt->cy = 0;
                    vt->view_offset = 0;
                }
            }
        } else if (cmd == 'l') {
            if (p0 == 25) vt->cursor_visible = false;
            else if (p0 == 1049 || p0 == 47 || p0 == 1047) {
                if (vt->in_alt_screen) {
                    memcpy(vt->grid, vt->alt_grid, sizeof(vt->grid));
                    vt->cx = vt->alt_saved_cx;
                    vt->cy = vt->alt_saved_cy;
                    vt->in_alt_screen = false;
                    clamp_cursor(vt);
                }
            }
        }
        return;
    }

    vt->pending_wrap = false;
    switch (cmd) {
        case 'A': // CUU
            vt->cy -= csi_p(vt, 0, 1);
            if (vt->cy < vt->scroll_top) vt->cy = vt->scroll_top;
            break;
        case 'B': // CUD
            vt->cy += csi_p(vt, 0, 1);
            if (vt->cy > vt->scroll_bot) vt->cy = vt->scroll_bot;
            break;
        case 'C': // CUF
            vt->cx += csi_p(vt, 0, 1);
            clamp_cursor(vt);
            break;
        case 'D': // CUB
            vt->cx -= csi_p(vt, 0, 1);
            clamp_cursor(vt);
            break;
        case 'E': // CNL
            vt->cy += csi_p(vt, 0, 1);
            vt->cx = 0;
            clamp_cursor(vt);
            break;
        case 'F': // CPL
            vt->cy -= csi_p(vt, 0, 1);
            vt->cx = 0;
            clamp_cursor(vt);
            break;
        case 'G': // CHA
            vt->cx = csi_p(vt, 0, 1) - 1;
            clamp_cursor(vt);
            break;
        case 'd': // VPA
            vt->cy = csi_p(vt, 0, 1) - 1;
            clamp_cursor(vt);
            break;
        case 'H':
        case 'f': // CUP
            vt->cy = csi_p(vt, 0, 1) - 1;
            vt->cx = csi_p(vt, 1, 1) - 1;
            clamp_cursor(vt);
            break;
        case 'J': { // ED
            int mode = (vt->nparams > 0) ? vt->params[0] : 0;
            if (mode == 0) {
                for (int c = vt->cx; c < vt->cols; c++) vt->grid[vt->cy][c] = blank_cell();
                for (int r = vt->cy + 1; r < vt->rows; r++) clear_row(vt, r);
            } else if (mode == 1) {
                for (int r = 0; r < vt->cy; r++) clear_row(vt, r);
                for (int c = 0; c <= vt->cx; c++) vt->grid[vt->cy][c] = blank_cell();
            } else if (mode == 2 || mode == 3) {
                clear_screen(vt);
            }
            break;
        }
        case 'K': { // EL
            int mode = (vt->nparams > 0) ? vt->params[0] : 0;
            if (mode == 0) {
                for (int c = vt->cx; c < vt->cols; c++) vt->grid[vt->cy][c] = blank_cell();
            } else if (mode == 1) {
                for (int c = 0; c <= vt->cx; c++) vt->grid[vt->cy][c] = blank_cell();
            } else if (mode == 2) {
                clear_row(vt, vt->cy);
            }
            break;
        }
        case 'P': { // DCH
            int n = csi_p(vt, 0, 1);
            for (int c = vt->cx; c < vt->cols; c++) {
                vt->grid[vt->cy][c] = (c + n < vt->cols) ? vt->grid[vt->cy][c + n] : blank_cell();
            }
            break;
        }
        case '@': { // ICH
            int n = csi_p(vt, 0, 1);
            for (int c = vt->cols - 1; c >= vt->cx; c--) {
                vt->grid[vt->cy][c] = (c - n >= vt->cx) ? vt->grid[vt->cy][c - n] : blank_cell();
            }
            break;
        }
        case 'X': { // ECH
            int n = csi_p(vt, 0, 1);
            for (int c = vt->cx; c < vt->cx + n && c < vt->cols; c++) {
                vt->grid[vt->cy][c] = blank_cell();
            }
            break;
        }
        case 'L': // IL
            scroll_down(vt, vt->cy, vt->scroll_bot, csi_p(vt, 0, 1));
            break;
        case 'M': // DL
            scroll_up(vt, vt->cy, vt->scroll_bot, csi_p(vt, 0, 1));
            break;
        case 'S': // SU
            scroll_up(vt, vt->scroll_top, vt->scroll_bot, csi_p(vt, 0, 1));
            break;
        case 'T': // SD
            scroll_down(vt, vt->scroll_top, vt->scroll_bot, csi_p(vt, 0, 1));
            break;
        case 'r': { // DECSTBM
            int top = csi_p(vt, 0, 1) - 1;
            int bot = csi_p(vt, 1, vt->rows) - 1;
            if (top < 0) top = 0;
            if (bot >= vt->rows) bot = vt->rows - 1;
            if (top < bot) {
                vt->scroll_top = top;
                vt->scroll_bot = bot;
            }
            vt->cx = vt->cy = 0;
            break;
        }
        case 'm': { // SGR
            if (vt->nparams == 0) {
                vt->cur_attr = 0;
            } else {
                for (int i = 0; i < vt->nparams; i++) {
                    int p = vt->params[i];
                    if (p == 0) vt->cur_attr = 0;
                    else if (p == 7) vt->cur_attr |= 1;
                    else if (p == 27) vt->cur_attr &= (uint8_t)~1;
                }
            }
            break;
        }
        case 's':
            vt->saved_cx = vt->cx;
            vt->saved_cy = vt->cy;
            break;
        case 'u':
            vt->cx = vt->saved_cx;
            vt->cy = vt->saved_cy;
            clamp_cursor(vt);
            break;
        case 'n': { // DSR
            if (vt->nparams > 0 && vt->params[0] == 6 && vt->reply_fn) {
                char resp[24];
                int n = snprintf(resp, sizeof(resp), "\x1b[%d;%dR", vt->cy + 1, vt->cx + 1);
                vt->reply_fn(resp, (size_t)n, vt->cb_ctx);
            }
            break;
        }
        default:
            break;
    }
}

void vt100_init(vt100_t *vt, vt_font_mode_t font_mode, vt_reply_fn_t reply_fn, vt_bell_fn_t bell_fn, void *ctx) {
    memset(vt, 0, sizeof(*vt));
    vt->reply_fn = reply_fn;
    vt->bell_fn = bell_fn;
    vt->cb_ctx = ctx;
    vt->cursor_visible = true;
    vt->history = heap_caps_calloc(VT_SCROLLBACK_LINES * VT_MAX_COLS, sizeof(vt_cell_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!vt->history) {
        vt->history = calloc(VT_SCROLLBACK_LINES * VT_MAX_COLS, sizeof(vt_cell_t));
    }
    vt100_set_mode(vt, font_mode);
    clear_screen(vt);
    vt->dirty = true;
}

void vt100_deinit(vt100_t *vt) {
    if (vt->history) {
        free(vt->history);
        vt->history = NULL;
    }
}

void vt100_set_mode(vt100_t *vt, vt_font_mode_t font_mode) {
    vt->font_mode = font_mode;
    if (font_mode == VT_FONT_COMPACT_48X11) {
        vt->cols = 80;
        vt->rows = 27;
    } else if (font_mode == VT_FONT_TINY_60X13) {
        vt->cols = 100;
        vt->rows = 34;
    } else {
        vt->cols = 57;
        vt->rows = 18;
    }
    vt->scroll_top = 0;
    vt->scroll_bot = vt->rows - 1;
    clamp_cursor(vt);
    vt->dirty = true;
}

void vt100_scroll_view(vt100_t *vt, int delta) {
    if (vt->in_alt_screen) return;
    vt->view_offset += delta;
    if (vt->view_offset < 0) vt->view_offset = 0;
    if (vt->view_offset > vt->hist_count) vt->view_offset = vt->hist_count;
    vt->dirty = true;
}

void vt100_snap_live(vt100_t *vt) {
    if (vt->view_offset != 0) {
        vt->view_offset = 0;
        vt->dirty = true;
    }
}

void vt100_feed(vt100_t *vt, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];

        // Handle UTF-8 continuation bytes gracefully
        if (vt->utf8_expect > 0) {
            if ((b & 0xC0) == 0x80) {
                vt->utf8_expect--;
                continue;
            }
            vt->utf8_expect = 0;
        }

        if (vt->esc_state == 0) {
            if (b == 0x1B) {
                vt->esc_state = 1;
            } else if (b == '\r') {
                vt->cx = 0;
                vt->pending_wrap = false;
            } else if (b == '\n' || b == '\v' || b == '\f') {
                newline(vt);
            } else if (b == '\b') {
                vt->pending_wrap = false;
                if (vt->cx > 0) vt->cx--;
            } else if (b == '\t') {
                vt->pending_wrap = false;
                int next_tab = (vt->cx + 8) & ~7;
                if (next_tab >= vt->cols) next_tab = vt->cols - 1;
                vt->cx = next_tab;
            } else if (b == 0x07) {
                if (vt->bell_fn) vt->bell_fn(vt->cb_ctx);
            } else if (b >= 0x20 && b <= 0x7E) {
                put_printable(vt, (char)b);
            } else if (b >= 0xC0) {
                if ((b & 0xE0) == 0xC0) vt->utf8_expect = 1;
                else if ((b & 0xF0) == 0xE0) vt->utf8_expect = 2;
                else if ((b & 0xF8) == 0xF0) vt->utf8_expect = 3;
                put_printable(vt, '?');
            }
        } else if (vt->esc_state == 1) {
            if (b == '[') {
                vt->esc_state = 2;
                vt->csi_priv = false;
                vt->nparams = 0;
                vt->cur_param = 0;
                vt->has_cur_param = false;
            } else if (b == ']') {
                vt->esc_state = 3; // OSC
            } else if (b == '(' || b == ')' || b == '*' || b == '+') {
                vt->esc_state = 4; // Charset designation (consume 1 byte)
            } else if (b == 'M') {
                // Reverse Index
                if (vt->cy == vt->scroll_top) scroll_down(vt, vt->scroll_top, vt->scroll_bot, 1);
                else if (vt->cy > 0) vt->cy--;
                vt->esc_state = 0;
            } else if (b == '7') {
                vt->saved_cx = vt->cx;
                vt->saved_cy = vt->cy;
                vt->esc_state = 0;
            } else if (b == '8') {
                vt->cx = vt->saved_cx;
                vt->cy = vt->saved_cy;
                clamp_cursor(vt);
                vt->esc_state = 0;
            } else if (b == 'c') {
                clear_screen(vt);
                vt->cx = vt->cy = 0;
                vt->cur_attr = 0;
                vt->esc_state = 0;
            } else {
                vt->esc_state = 0;
            }
        } else if (vt->esc_state == 2) {
            if (b == '?' || b == '>' || b == '=') {
                vt->csi_priv = true;
            } else if (b >= '0' && b <= '9') {
                vt->cur_param = vt->cur_param * 10 + (b - '0');
                vt->has_cur_param = true;
            } else if (b == ';') {
                if (vt->nparams < 8) vt->params[vt->nparams++] = vt->has_cur_param ? vt->cur_param : 0;
                vt->cur_param = 0;
                vt->has_cur_param = false;
            } else if (b >= 0x40 && b <= 0x7E) {
                handle_csi(vt, b);
                vt->esc_state = 0;
            } else if (b == 0x1B) {
                vt->esc_state = 1;
            }
        } else if (vt->esc_state == 3) {
            // OSC terminates with BEL (0x07) or ST (ESC \)
            if (b == 0x07) vt->esc_state = 0;
            else if (b == 0x1B) vt->esc_state = 4;
        } else if (vt->esc_state == 4) {
            vt->esc_state = 0;
        }
    }
    vt->dirty = true;
}

void vt100_render(vt100_t *vt) {
    byok_gfx_clear(true);
    int cw = (vt->font_mode == VT_FONT_COMPACT_48X11) ? 10 : ((vt->font_mode == VT_FONT_TINY_60X13) ? 8 : 14);
    int ch = (vt->font_mode == VT_FONT_COMPACT_48X11) ? 16 : ((vt->font_mode == VT_FONT_TINY_60X13) ? 13 : 24);
    int x_off = 0;
    int y_off = 4;

    for (int r = 0; r < vt->rows; r++) {
        const vt_cell_t *row_cells = NULL;
        bool is_live_row = false;
        int live_r = r - vt->view_offset;
        if (live_r >= 0) {
            row_cells = vt->grid[live_r];
            is_live_row = true;
        } else if (vt->history && vt->hist_count > 0) {
            int back = -live_r;
            if (back <= vt->hist_count) {
                int hidx = (vt->hist_head - back + VT_SCROLLBACK_LINES) % VT_SCROLLBACK_LINES;
                row_cells = &vt->history[hidx * VT_MAX_COLS];
            }
        }

        if (!row_cells) continue;
        int py = y_off + r * ch;
        for (int c = 0; c < vt->cols; c++) {
            bool inv = (row_cells[c].attr & 1) != 0;
            if (is_live_row && vt->view_offset == 0 && vt->cursor_visible &&
                live_r == vt->cy && c == vt->cx) {
                inv = !inv;
            }
            char ch_c = row_cells[c].ch ? row_cells[c].ch : ' ';
            int px = x_off + c * cw;
            if (vt->font_mode == VT_FONT_COMPACT_48X11)      byok_gfx_char5x7_s(px, py, ch_c, 2, inv);
            else if (vt->font_mode == VT_FONT_TINY_60X13)    byok_gfx_char7x12(px, py, ch_c, inv);
            else                                             byok_gfx_char7x12_s(px, py, ch_c, 2, inv);
        }
    }

    // Compact bottom touch utility bar (y = 442..480) inside 800x480 landscape terminal
    int sh = BYOK_LCD_H, sw = BYOK_LCD_W;
    int bar_y = sh - 36;
    byok_gfx_fill_rect(0, bar_y, sw, 36, false);
    byok_gfx_hline(0, bar_y, sw, true);
    static const char *keys[6] = {"CTRL+C", "ESC", "TAB", "FONT", "MENU", "FULL REF"};
    int seg = sw / 6;
    for (int k = 0; k < 6; k++) {
        int x0 = k * seg;
        if (k > 0) byok_gfx_vline(x0, bar_y + 6, 24, true);
        int tw = byok_gfx_ui_width_s(keys[k], 2);
        byok_gfx_str_ui_s(x0 + (seg - tw) / 2, bar_y + 12, keys[k], 2, false);
    }

    if (vt->view_offset > 0) {
        char badge[20];
        snprintf(badge, sizeof(badge), "SCROLL -%d", vt->view_offset);
        int bw = byok_gfx_ui_width_s(badge, 2) + 12;
        byok_gfx_fill_rect(sw - bw, 0, bw, 22, true);
        byok_gfx_str_ui_s(sw - bw + 6, 5, badge, 2, true);
    }

    byok_lcd_flush();
    vt->dirty = false;
}
