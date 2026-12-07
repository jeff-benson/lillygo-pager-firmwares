// Pager keyboard layout and modifier handling.
//
// Physical layout (4x10 matrix):
//   q w e r t y u i o p
//   a s d f g h j k l ENTER
//   ALT z x c v b n m SHIFT(aA) BACKSPACE
//   SPACE
//
// Layers (matching LilyGo's factory firmware where it defines one):
//   - SHIFT ("aA") key        -> capital letters. Hold it while typing, or tap it once
//                                and it applies to the next key only (like a phone).
//   - ALT                     -> same: hold, or tap for the next key only
//   - SPACE held + key        -> symbol layer printed on the keycaps (1-0, * / + - = : ' " @, _ $ ; ? ! , .)
//   - ALT held + key          -> extra symbols not printed on the keys:
//                                q#  w%  e&  r(  t)  y[  u]  i{  o}  p\  a<  s>  d^  f~  g`  h|
//   - SPACE tapped alone      -> a space character
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool shift;         // held down
    bool alt;
    bool shift_once;    // tapped: applies to the next character only
    bool alt_once;
    bool shift_used;    // a character was typed while it was held (so releasing isn't a tap)
    bool alt_used;
    bool space_down;
    bool space_used;    // a symbol was typed while space was held
} kb_state_t;

typedef enum {
    KB_NONE = 0,
    KB_CHAR,        // *out holds a printable ASCII character
    KB_ENTER,
    KB_BACKSPACE,
    KB_MODS,        // modifier state changed (redraw the indicator)
} kb_result_t;

// Feed one matrix key transition; returns what (if anything) was typed.
kb_result_t kb_process(kb_state_t *st, uint8_t key, bool pressed, char *out);

// Short description of the active modifier for an on-screen indicator ("" if none).
const char *kb_mod_label(const kb_state_t *st);

// Raw layer lookups (0 if the key has nothing on that layer).
char kb_base_char(uint8_t key);
char kb_symbol_char(uint8_t key);
char kb_alt_char(uint8_t key);
