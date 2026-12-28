// Full USB/BLE HID usage code to byok_key_t translator (terminal-complete: ASCII, Ctrl, Alt, Tab, Esc, Arrows, F1-F12)

#include "byok_bsp.h"

#define MOD_CTRL  (0x01 | 0x10)
#define MOD_SHIFT (0x02 | 0x20)
#define MOD_ALT   (0x04 | 0x40)

static const char *NUM_LO = "1234567890";
static const char *NUM_HI = "!@#$%^&*()";

static char map_sym(uint8_t u, bool shift) {
    switch (u) {
        case 0x2D: return shift ? '_' : '-';
        case 0x2E: return shift ? '+' : '=';
        case 0x2F: return shift ? '{' : '[';
        case 0x30: return shift ? '}' : ']';
        case 0x31: return shift ? '|' : '\\';
        case 0x32: return shift ? '~' : '#'; // Non-US #/~
        case 0x33: return shift ? ':' : ';';
        case 0x34: return shift ? '"' : '\'';
        case 0x35: return shift ? '~' : '`';
        case 0x36: return shift ? '<' : ',';
        case 0x37: return shift ? '>' : '.';
        case 0x38: return shift ? '?' : '/';
        default:   return 0;
    }
}

bool byok_keymap_from_hid(uint8_t modifiers, uint8_t usage, byok_key_t *out) {
    if (!out || usage <= 1) return false;
    bool ctrl  = (modifiers & MOD_CTRL) != 0;
    bool shift = (modifiers & MOD_SHIFT) != 0;
    bool alt   = (modifiers & MOD_ALT) != 0;

    out->kind  = BYOK_KEY_NONE;
    out->ch    = 0;
    out->ctrl  = ctrl;
    out->alt   = alt;
    out->shift = shift;

    switch (usage) {
        case 0x28: out->kind = BYOK_KEY_ENTER; return true;
        case 0x29: out->kind = BYOK_KEY_ESC;   return true;
        case 0x2A: out->kind = BYOK_KEY_BKSP;  return true;
        case 0x2B: out->kind = BYOK_KEY_TAB;   return true;
        case 0x49: out->kind = BYOK_KEY_INS;   return true;
        case 0x4A: out->kind = BYOK_KEY_HOME;  return true;
        case 0x4B: out->kind = BYOK_KEY_PGUP;  return true;
        case 0x4C: out->kind = BYOK_KEY_DEL;   return true;
        case 0x4D: out->kind = BYOK_KEY_END;   return true;
        case 0x4E: out->kind = BYOK_KEY_PGDN;  return true;
        case 0x4F: out->kind = BYOK_KEY_RIGHT; return true;
        case 0x50: out->kind = BYOK_KEY_LEFT;  return true;
        case 0x51: out->kind = BYOK_KEY_DOWN;  return true;
        case 0x52: out->kind = BYOK_KEY_UP;    return true;
        default: break;
    }

    if (usage >= 0x3A && usage <= 0x45) {
        out->kind = (byok_key_kind_t)(BYOK_KEY_F1 + (usage - 0x3A));
        return true;
    }

    if (ctrl) {
        if (usage >= 0x04 && usage <= 0x1D) {
            out->kind = BYOK_KEY_CHAR;
            out->ch = (char)(usage - 0x04 + 1); // Ctrl+A=0x01 .. Ctrl+Z=0x1A
            return true;
        }
        if (usage == 0x2F) { out->kind = BYOK_KEY_ESC; return true; }                   // Ctrl+[
        if (usage == 0x31) { out->kind = BYOK_KEY_CHAR; out->ch = 0x1C; return true; }  // Ctrl+backslash
        if (usage == 0x30) { out->kind = BYOK_KEY_CHAR; out->ch = 0x1D; return true; }  // Ctrl+]
        if (usage == 0x23) { out->kind = BYOK_KEY_CHAR; out->ch = 0x1E; return true; } // Ctrl+6 (^^)
        if (usage == 0x2D) { out->kind = BYOK_KEY_CHAR; out->ch = 0x1F; return true; } // Ctrl+- (^_)
        if (usage == 0x2C) { out->kind = BYOK_KEY_CHAR; out->ch = 0x00; return true; } // Ctrl+Space
        return false;
    }

    if (usage >= 0x04 && usage <= 0x1D) {
        out->kind = BYOK_KEY_CHAR;
        out->ch = (char)((shift ? 'A' : 'a') + (usage - 0x04));
        return true;
    }
    if (usage >= 0x1E && usage <= 0x27) {
        out->kind = BYOK_KEY_CHAR;
        out->ch = shift ? NUM_HI[usage - 0x1E] : NUM_LO[usage - 0x1E];
        return true;
    }
    if (usage == 0x2C) {
        out->kind = BYOK_KEY_CHAR;
        out->ch = ' ';
        return true;
    }
    char s = map_sym(usage, shift);
    if (s) {
        out->kind = BYOK_KEY_CHAR;
        out->ch = s;
        return true;
    }
    return false;
}
