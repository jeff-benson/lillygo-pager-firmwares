// Dial-driven UI widgets.
// Everywhere: turn the dial = move, press the dial = confirm, hold the dial = back.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_HEADER_H 32
#define UI_FOOTER_H 18
#define UI_BODY_Y   (UI_HEADER_H + 6)

void ui_header(const char *title, const char *right);
void ui_footer(const char *hint);
void ui_body_clear(void);

// Scrollable list. Returns the chosen index, or -1 if the user held the dial (back).
// `initial` is the highlighted entry on entry.
int ui_menu(const char *title, const char *const *items, int count, int initial, const char *hint);

// Single-line text entry using the QWERTY keyboard. ENTER or a dial press confirms
// (returns true); holding the dial cancels (returns false). `mask` shows '*' for all
// but the last typed character.
bool ui_text_input(const char *title, const char *prompt, char *buf, size_t maxlen, bool mask);

// Yes/No question; dial selects, press confirms. Hold = No.
bool ui_confirm(const char *title, const char *question, bool default_yes);

// Full-screen message: up to 6 lines, centered.
void ui_message(const char *title, const char *const *lines, int count, uint16_t color);
