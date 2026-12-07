#include "ui.h"

#include <stdio.h>
#include <string.h>
#include "board.h"
#include "display.h"
#include "keymap.h"

#define ROW_H      26
#define TEXT_SCALE 2
#define LIST_Y     (UI_HEADER_H + 4)
#define LIST_ROWS  ((DISP_H - LIST_Y - UI_FOOTER_H) / ROW_H)

void ui_header(const char *title, const char *right)
{
    display_fill(0, 0, DISP_W, UI_HEADER_H, COL_ACCENT);
    display_text(10, 8, title, COL_BLACK, COL_ACCENT, 2);
    if (right && *right) {
        int w = display_text_width(right, 2);
        display_text(DISP_W - 10 - w, 8, right, COL_BLACK, COL_ACCENT, 2);
    }
}

void ui_footer(const char *hint)
{
    display_fill(0, DISP_H - UI_FOOTER_H, DISP_W, UI_FOOTER_H, COL_DKGREY);
    if (hint) {
        display_text(6, DISP_H - UI_FOOTER_H + 5, hint, COL_GREY, COL_DKGREY, 1);
    }
}

void ui_body_clear(void)
{
    display_fill(0, UI_HEADER_H, DISP_W, DISP_H - UI_HEADER_H - UI_FOOTER_H, COL_BLACK);
}

static void draw_row(int slot, const char *text, bool selected)
{
    int y = LIST_Y + slot * ROW_H;
    uint16_t bg = selected ? COL_WHITE : COL_BLACK;
    uint16_t fg = selected ? COL_BLACK : COL_WHITE;
    display_fill(0, y, DISP_W, ROW_H, bg);
    if (text) {
        display_text(12, y + (ROW_H - 16) / 2, text, fg, bg, TEXT_SCALE);
    }
}

static void draw_list(const char *const *items, int count, int top, int sel)
{
    for (int slot = 0; slot < LIST_ROWS; slot++) {
        int i = top + slot;
        draw_row(slot, i < count ? items[i] : NULL, i == sel);
    }
    // Scroll indicator
    if (count > LIST_ROWS) {
        int track_h = LIST_ROWS * ROW_H;
        int thumb_h = track_h * LIST_ROWS / count;
        int thumb_y = LIST_Y + track_h * top / count;
        display_fill(DISP_W - 4, LIST_Y, 4, track_h, COL_DKGREY);
        display_fill(DISP_W - 4, thumb_y, 4, thumb_h, COL_ACCENT);
    }
}

int ui_menu(const char *title, const char *const *items, int count, int initial, const char *hint)
{
    if (count <= 0) {
        return -1;
    }
    int sel = (initial >= 0 && initial < count) ? initial : 0;
    int top = sel >= LIST_ROWS ? sel - LIST_ROWS + 1 : 0;

    ui_header(title, NULL);
    ui_footer(hint ? hint : "Turn: select   Press: OK   Hold: back");
    ui_body_clear();
    draw_list(items, count, top, sel);
    board_input_flush();

    input_event_t ev;
    while (true) {
        if (!board_input_get(&ev, portMAX_DELAY)) {
            continue;
        }
        int prev_sel = sel, prev_top = top;
        switch (ev.type) {
        case INPUT_ROT_CW:
            sel = (sel + 1) % count;
            break;
        case INPUT_ROT_CCW:
            sel = (sel - 1 + count) % count;
            break;
        case INPUT_BTN_CLICK:
            return sel;
        case INPUT_BTN_LONG:
            return -1;
        case INPUT_KEY:
            if (ev.pressed && ev.key == KEY_ENTER) {
                return sel;
            }
            break;
        }
        if (sel == prev_sel) {
            continue;
        }
        if (sel < top) {
            top = sel;
        } else if (sel >= top + LIST_ROWS) {
            top = sel - LIST_ROWS + 1;
        }
        if (top != prev_top) {
            draw_list(items, count, top, sel);
        } else {
            draw_row(prev_sel - top, items[prev_sel], false);
            draw_row(sel - top, items[sel], true);
        }
    }
}

static void draw_input_field(const char *buf, bool mask)
{
    const int y = 110;
    const int max_chars = (DISP_W - 24) / 16;
    char shown[64];
    size_t len = strlen(buf);
    // Show the tail of the string if it is longer than the field.
    size_t start = len > (size_t)(max_chars - 1) ? len - (max_chars - 1) : 0;
    size_t n = 0;
    for (size_t i = start; i < len && n < sizeof(shown) - 2; i++) {
        shown[n++] = (mask && i + 1 < len) ? '*' : buf[i];
    }
    shown[n++] = '_';
    shown[n] = 0;
    display_fill(8, y - 6, DISP_W - 16, 28, COL_DKGREY);
    display_text(12, y, shown, COL_WHITE, COL_DKGREY, 2);
}

// One line under the input field saying which modifier the next key will use.
static void draw_mod_indicator(const kb_state_t *st)
{
    const int y = 146;
    display_fill(8, y - 2, DISP_W - 16, 12, COL_BLACK);
    const char *label = kb_mod_label(st);
    if (label[0]) {
        display_text(12, y, label, COL_ACCENT, COL_BLACK, 1);
    }
}

bool ui_text_input(const char *title, const char *prompt, char *buf, size_t maxlen, bool mask)
{
    ui_header(title, NULL);
    ui_footer("ENTER: OK  Hold dial: cancel  Hold Spc: 1-0/sym  aA: tap");
    ui_body_clear();
    display_text(12, 60, prompt, COL_WHITE, COL_BLACK, 2);
    draw_input_field(buf, mask);
    board_input_flush();

    kb_state_t st = {0};
    input_event_t ev;
    while (true) {
        if (!board_input_get(&ev, portMAX_DELAY)) {
            continue;
        }
        if (ev.type == INPUT_BTN_CLICK) {
            return true;
        }
        if (ev.type == INPUT_BTN_LONG) {
            return false;
        }
        if (ev.type != INPUT_KEY) {
            continue;
        }
        char c;
        size_t len = strlen(buf);
        switch (kb_process(&st, ev.key, ev.pressed, &c)) {
        case KB_ENTER:
            return true;
        case KB_BACKSPACE:
            if (len) {
                buf[len - 1] = 0;
            }
            break;
        case KB_CHAR:
            if (len + 1 < maxlen) {
                buf[len] = c;
                buf[len + 1] = 0;
            }
            break;
        case KB_MODS:
            draw_mod_indicator(&st);
            continue;
        default:
            continue;
        }
        draw_input_field(buf, mask);
        draw_mod_indicator(&st);
    }
}

bool ui_confirm(const char *title, const char *question, bool default_yes)
{
    ui_header(title, NULL);
    ui_footer("Turn: choose   Press: OK   Hold: no");
    ui_body_clear();
    display_text_centered(70, question, COL_WHITE, COL_BLACK, 2);
    bool yes = default_yes;
    board_input_flush();

    while (true) {
        const int y = 130, bw = 140, bh = 34;
        uint16_t ybg = yes ? COL_ACCENT : COL_DKGREY, nbg = yes ? COL_DKGREY : COL_ACCENT;
        display_fill(80, y, bw, bh, ybg);
        display_text(80 + (bw - 48) / 2, y + 9, "Yes", COL_BLACK, ybg, 2);
        display_fill(DISP_W - 80 - bw, y, bw, bh, nbg);
        display_text(DISP_W - 80 - bw + (bw - 32) / 2, y + 9, "No", COL_BLACK, nbg, 2);

        input_event_t ev;
        while (board_input_get(&ev, portMAX_DELAY)) {
            if (ev.type == INPUT_ROT_CW || ev.type == INPUT_ROT_CCW) {
                yes = !yes;
                break;
            }
            if (ev.type == INPUT_BTN_CLICK || (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
                return yes;
            }
            if (ev.type == INPUT_BTN_LONG) {
                return false;
            }
        }
    }
}

void ui_message(const char *title, const char *const *lines, int count, uint16_t color)
{
    ui_header(title, NULL);
    ui_body_clear();
    if (count > 6) {
        count = 6;
    }
    int body_h = DISP_H - UI_HEADER_H - UI_FOOTER_H;
    int y = UI_HEADER_H + (body_h - count * 24) / 2;
    for (int i = 0; i < count; i++) {
        display_text_centered(y + i * 24, lines[i], i == 0 ? color : COL_WHITE, COL_BLACK, 2);
    }
}
