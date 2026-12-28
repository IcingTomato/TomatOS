#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VT_MAX_COLS 100
#define VT_MAX_ROWS 34
#define VT_SCROLLBACK_LINES 200

typedef void (*vt_reply_fn_t)(const char *data, size_t len, void *ctx);
typedef void (*vt_bell_fn_t)(void *ctx);

typedef struct {
    char ch;
    uint8_t attr; // bit0: inverse
} vt_cell_t;

typedef enum {
    VT_FONT_COMPACT_48X11 = 0, // 80x28 Landscape (10x16 scaled 5x7) — default crisp workstation grid!
    VT_FONT_TINY_60X13    = 1, // 100x34 Landscape (8x12 crisp 7x12) — high-density server terminal!
    VT_FONT_STD_40X10     = 2  // 66x20 Landscape (12x20 large) — relaxed large terminal!
} vt_font_mode_t;

typedef struct {
    int cols;
    int rows;
    vt_font_mode_t font_mode;

    int cx, cy;
    int saved_cx, saved_cy;
    int scroll_top, scroll_bot;
    uint8_t cur_attr;
    bool cursor_visible;
    bool pending_wrap;

    // Active screen + alternate screen (in PSRAM or static)
    vt_cell_t grid[VT_MAX_ROWS][VT_MAX_COLS];
    vt_cell_t alt_grid[VT_MAX_ROWS][VT_MAX_COLS];
    bool in_alt_screen;
    int alt_saved_cx, alt_saved_cy;

    // 200-line scrollback ring buffer (allocated in PSRAM)
    vt_cell_t *history; // VT_SCROLLBACK_LINES * VT_MAX_COLS
    int hist_head;      // next write slot
    int hist_count;     // valid stored lines (0..VT_SCROLLBACK_LINES)
    int view_offset;    // 0 = live bottom, >0 = lines scrolled up

    // ANSI escape state machine
    int esc_state;      // 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=ESC_CHARSET
    bool csi_priv;
    int params[8];
    int nparams;
    int cur_param;
    bool has_cur_param;
    int utf8_expect;

    vt_reply_fn_t reply_fn;
    vt_bell_fn_t bell_fn;
    void *cb_ctx;
    bool dirty;
} vt100_t;

void vt100_init(vt100_t *vt, vt_font_mode_t font_mode, vt_reply_fn_t reply_fn, vt_bell_fn_t bell_fn, void *ctx);
void vt100_deinit(vt100_t *vt);
void vt100_set_mode(vt100_t *vt, vt_font_mode_t font_mode);
void vt100_feed(vt100_t *vt, const uint8_t *data, size_t len);
void vt100_scroll_view(vt100_t *vt, int delta); // +N scrolls up into history, -N down
void vt100_snap_live(vt100_t *vt);
void vt100_render(vt100_t *vt);
