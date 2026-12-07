#include "keymap.h"

#include <ctype.h>
#include "board.h"

static const char s_base[KB_ROWS * KB_COLS] = {
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p',
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', 0,
    0,   'z', 'x', 'c', 'v', 'b', 'n', 'm', 0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

static const char s_symbol[KB_ROWS * KB_COLS] = {
    '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    '*', '/', '+', '-', '=', ':', '\'', '"', '@', 0,
    0,   '_', '$', ';', '?', '!', ',', '.', 0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

static const char s_alt[KB_ROWS * KB_COLS] = {
    '#', '%', '&', '(', ')', '[', ']', '{', '}', '\\',
    '<', '>', '^', '~', '`', '|', 0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

char kb_base_char(uint8_t key)   { return key < KB_ROWS * KB_COLS ? s_base[key] : 0; }
char kb_symbol_char(uint8_t key) { return key < KB_ROWS * KB_COLS ? s_symbol[key] : 0; }
char kb_alt_char(uint8_t key)    { return key < KB_ROWS * KB_COLS ? s_alt[key] : 0; }

kb_result_t kb_process(kb_state_t *st, uint8_t key, bool pressed, char *out)
{
    switch (key) {
    case KEY_CAPS:
        if (pressed) {
            st->shift = true;
            st->shift_used = false;
        } else {
            st->shift = false;
            if (!st->shift_used) {
                st->shift_once = !st->shift_once;   // a tap: toggle "next key is capital"
            }
        }
        return KB_MODS;
    case KEY_ALT:
        if (pressed) {
            st->alt = true;
            st->alt_used = false;
        } else {
            st->alt = false;
            if (!st->alt_used) {
                st->alt_once = !st->alt_once;
            }
        }
        return KB_MODS;
    case KEY_SPACE:
        if (pressed) {
            st->space_down = true;
            st->space_used = false;
            return KB_MODS;
        }
        st->space_down = false;
        if (!st->space_used) {
            *out = ' ';
            return KB_CHAR;
        }
        return KB_NONE;
    case KEY_ENTER:
        return pressed ? KB_ENTER : KB_NONE;
    case KEY_BACKSPACE:
        return pressed ? KB_BACKSPACE : KB_NONE;
    default:
        break;
    }

    if (!pressed) {
        return KB_NONE;
    }

    char c = 0;
    if (st->space_down) {
        c = kb_symbol_char(key);
        if (c) {
            st->space_used = true;
        }
    } else if (st->alt || st->alt_once) {
        c = kb_alt_char(key);
        if (c) {
            st->alt_used = st->alt;
            st->alt_once = false;
        }
    } else {
        c = kb_base_char(key);
        if (c && (st->shift || st->shift_once)) {
            c = (char)toupper((unsigned char)c);
            st->shift_used = st->shift;
            st->shift_once = false;
        }
    }
    if (!c) {
        return KB_NONE;
    }
    *out = c;
    return KB_CHAR;
}

const char *kb_mod_label(const kb_state_t *st)
{
    if (st->space_down) {
        return "Symbols: 1-0 * / + - = : ' \" @ _ $ ; ? ! , .";
    }
    if (st->alt || st->alt_once) {
        return "Alt: # % & ( ) [ ] { } \\ < > ^ ~ ` |";
    }
    if (st->shift || st->shift_once) {
        return "Capital letter";
    }
    return "";
}
