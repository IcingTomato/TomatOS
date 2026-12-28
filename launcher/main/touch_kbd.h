// Crisp 480x800 E-Ink On-Screen Touch QWERTY Keyboard for TomatOS Paper Edition
// Geometry: y = 496..734 (4 rows x 60px pitch, 54px tall keys), leaving y = 742..800 for Metro bottom bar.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "byok_bsp.h"

#define TOUCH_KBD_Y0   496
#define TOUCH_KBD_ROW_H 54
#define TOUCH_KBD_PITCH 60
#define TOUCH_KBD_Y1   (TOUCH_KBD_Y0 + 4 * TOUCH_KBD_PITCH) // 736

typedef enum {
    TKBD_LOWER = 0,
    TKBD_UPPER,
    TKBD_SYM1,
    TKBD_SYM2,
} tkbd_layer_t;

static const char *const TKBD_R0[4] = {
    "qwertyuiop",
    "QWERTYUIOP",
    "1234567890",
    "1234567890",
};
static const char *const TKBD_R1[4] = {
    "asdfghjkl",
    "ASDFGHJKL",
    "@#$%&*-_+",
    "~`|\\^<>=\"",
};
static const char *const TKBD_R2[4] = {
    "zxcvbnm",
    "ZXCVBNM",
    "!?/.,:;",
    "()[]{}\'+",
};

static inline void tkbd_draw_key(int x, int y, int w, int h, const char *label, bool big_char, bool invert) {
    byok_gfx_fill_round_rect(x, y, w, h, 5, invert);
    if (!invert) byok_gfx_round_rect(x, y, w, h, 5, true);
    if (!label || !label[0]) return;

    if (big_char && label[1] == '\0') {
        int tx = x + (w - 14) / 2;
        int ty = y + (h - 24) / 2;
        byok_gfx_char7x12_s(tx, ty, label[0], 2, invert);
    } else {
        int tw = byok_gfx_ui_width_s(label, 2);
        int tx = x + (w - tw) / 2;
        int ty = y + (h - 12) / 2;
        byok_gfx_str_ui_s_max(tx, ty, label, x + w - 2, 2, invert);
    }
}

static inline void touch_kbd_draw(tkbd_layer_t layer, const char *ok_label) {
    int sw = BYOK_LCD_W;
    if (layer > TKBD_SYM2) layer = TKBD_LOWER;

    byok_gfx_fill_rect(0, TOUCH_KBD_Y0 - 6, sw, TOUCH_KBD_Y1 - TOUCH_KBD_Y0 + 8, false);
    byok_gfx_hline(0, TOUCH_KBD_Y0 - 6, sw, true);

    char ch[2] = {0, 0};

    // Row 0: 10 keys (x = 2 + i*48, w = 44)
    int y0 = TOUCH_KBD_Y0;
    for (int i = 0; i < 10; i++) {
        ch[0] = TKBD_R0[layer][i];
        tkbd_draw_key(2 + i * 48, y0, 44, TOUCH_KBD_ROW_H, ch, true, false);
    }

    // Row 1: 9 keys centered (x = 26 + i*48, w = 44)
    int y1 = TOUCH_KBD_Y0 + TOUCH_KBD_PITCH;
    for (int i = 0; i < 9; i++) {
        ch[0] = TKBD_R1[layer][i];
        tkbd_draw_key(26 + i * 48, y1, 44, TOUCH_KBD_ROW_H, ch, true, false);
    }

    // Row 2: [SHIFT/SYM2] + 7 keys + [DEL]
    int y2 = TOUCH_KBD_Y0 + 2 * TOUCH_KBD_PITCH;
    const char *shf_lbl = (layer == TKBD_LOWER) ? "SHF" :
                          (layer == TKBD_UPPER) ? "CAP" :
                          (layer == TKBD_SYM1)  ? "MORE" : "SYM";
    bool shf_inv = (layer == TKBD_UPPER || layer == TKBD_SYM2);
    tkbd_draw_key(4, y2, 64, TOUCH_KBD_ROW_H, shf_lbl, false, shf_inv);
    for (int i = 0; i < 7; i++) {
        ch[0] = TKBD_R2[layer][i];
        tkbd_draw_key(72 + i * 48, y2, 44, TOUCH_KBD_ROW_H, ch, true, false);
    }
    tkbd_draw_key(412, y2, 64, TOUCH_KBD_ROW_H, "DEL", false, false);

    // Row 3: [123/ABC] [.] [SPACE] [_] [OK/DONE]
    int y3 = TOUCH_KBD_Y0 + 3 * TOUCH_KBD_PITCH;
    bool is_sym = (layer >= TKBD_SYM1);
    tkbd_draw_key(4,   y3, 86,  TOUCH_KBD_ROW_H, is_sym ? "ABC" : "123", false, is_sym);
    tkbd_draw_key(94,  y3, 52,  TOUCH_KBD_ROW_H, is_sym ? "-" : ".", true, false);
    tkbd_draw_key(150, y3, 176, TOUCH_KBD_ROW_H, "SPACE", false, false);
    tkbd_draw_key(330, y3, 52,  TOUCH_KBD_ROW_H, is_sym ? "/" : "_", true, false);
    tkbd_draw_key(386, y3, 90,  TOUCH_KBD_ROW_H, ok_label ? ok_label : "OK", false, true);
}

// Returns:
//  >0 : ASCII character ('\b' for DEL, '\n' for OK/ENTER, or printable char)
//   0 : Layer toggled (caller should re-render)
//  -1 : Tap was outside the keyboard area
static inline int touch_kbd_hit(int x, int y, tkbd_layer_t *layer) {
    if (y < TOUCH_KBD_Y0 - 4 || y >= TOUCH_KBD_Y1) return -1;
    int row = (y - TOUCH_KBD_Y0) / TOUCH_KBD_PITCH;
    if (row < 0) row = 0;
    if (row > 3) row = 3;
    tkbd_layer_t cur = *layer;
    if (cur > TKBD_SYM2) cur = TKBD_LOWER;

    if (row == 0) {
        int col = (x - 2) / 48;
        if (col < 0) col = 0;
        if (col > 9) col = 9;
        return (int)(unsigned char)TKBD_R0[cur][col];
    }
    if (row == 1) {
        int col = (x - 26) / 48;
        if (col < 0) col = 0;
        if (col > 8) col = 8;
        return (int)(unsigned char)TKBD_R1[cur][col];
    }
    if (row == 2) {
        if (x < 70) {
            if (cur == TKBD_LOWER)      *layer = TKBD_UPPER;
            else if (cur == TKBD_UPPER) *layer = TKBD_LOWER;
            else if (cur == TKBD_SYM1)  *layer = TKBD_SYM2;
            else                        *layer = TKBD_SYM1;
            return 0;
        }
        if (x >= 410) return '\b';
        int col = (x - 72) / 48;
        if (col < 0) col = 0;
        if (col > 6) col = 6;
        return (int)(unsigned char)TKBD_R2[cur][col];
    }
    // Row 3
    if (x < 92) {
        *layer = (cur >= TKBD_SYM1) ? TKBD_LOWER : TKBD_SYM1;
        return 0;
    }
    if (x < 148) return (cur >= TKBD_SYM1) ? '-' : '.';
    if (x < 328) return ' ';
    if (x < 384) return (cur >= TKBD_SYM1) ? '/' : '_';
    return '\n';
}
