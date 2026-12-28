#pragma once

#include <stdbool.h>
#include <stdint.h>

// SD-backed CJK + Serif Latin bitmap font renderer ("BFNT" v1 format)
// Supports 16x16 (row_bytes=2), 20x20 (row_bytes=3), 24x24 (row_bytes=3), 28x28 (row_bytes=4)!
// PaperMono-Lite's 8 MB OPI PSRAM caches the active font pack completely in RAM for instant page turns.

typedef enum {
    RDR_FONT_16 = 0, // 16px Songti CJK + 7x12 ASCII (compact high-density reading)
    RDR_FONT_20 = 1, // 20px Songti CJK + Georgia Serif Latin (crisp paperback default!)
    RDR_FONT_24 = 2, // 24px Songti CJK + Georgia Serif Latin (comfortable medium)
    RDR_FONT_28 = 3, // 28px Songti CJK + Georgia Serif Latin (large print)
    RDR_FONT_COUNT = 4,
} rdr_font_mode_t;

void cjk_font_init(void);
void cjk_font_deinit(void);
bool cjk_font_has_size(int px); // 16, 20, 24, 28

// Decode next UTF-8 codepoint from *p (bounded by end). Advances *p safely.
uint32_t utf8_next(const char **p, const char *end);

// Measure width & line metrics for active font mode
int  rdr_line_height(rdr_font_mode_t mode);
int  rdr_glyph_height(rdr_font_mode_t mode);
int  rdr_char_width(uint32_t cp, rdr_font_mode_t mode);

// Draw single Unicode codepoint at (x, y); returns horizontal advance in pixels.
int  rdr_draw_cp(int x, int y, uint32_t cp, rdr_font_mode_t mode, bool invert);

// Draw UTF-8 string up to max_x (clipped cleanly, supports Simplified/Traditional CJK + ASCII mixed)
int  rdr_draw_utf8_max(int x, int y, const char *s, int max_x, rdr_font_mode_t mode, bool invert);

// Draw UTF-8 string up to max_x with clean "..." ellipsis if truncated
int  rdr_draw_utf8_ellip(int x, int y, const char *s, int max_x, rdr_font_mode_t mode, bool invert);
