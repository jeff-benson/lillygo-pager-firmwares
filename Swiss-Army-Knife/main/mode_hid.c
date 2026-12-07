// Mode 3: USB keyboard.
//
// Standard boot-protocol HID keyboard: no drivers anywhere, and it also works in
// BIOS/UEFI setup screens and boot loaders. Keycodes are sent for a US layout.
//
// Key mapping (see README for the full table):
//   letters / ENTER / BACKSPACE    as labelled; SHIFT (aA) held = Shift
//   SPACE held + key               symbol on the keycap (1-0, * / + - = : ' " @ _ $ ; ? ! , .)
//   SPACE tapped                   space
//   ALT + q..p, a..h               # % & ( ) [ ] { } \  < > ^ ~ ` |
//   ALT + z / x                    Esc / Tab
//   ALT + c / v / b                one-shot Ctrl / Alt / GUI(Win, Cmd) for the next key
//   ALT + n                        Ctrl+Alt+Delete
//   ALT + m or ALT + BACKSPACE     Delete
//   ALT + j / k / l / ENTER        Home / End / Page Up / Page Down
//   ALT + SHIFT + q..p, a, s       F1..F10, F11, F12
//   Dial turn                      Down / Up arrow   (ALT held: Right / Left)
//   Dial press                     Enter
//   Dial hold                      leave keyboard mode

#include <stdio.h>
#include <string.h>
#include "board.h"
#include "display.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "keymap.h"
#include "modes.h"
#include "tusb.h"
#include "ui.h"
#include "usb_hid_report.h"
#include "usb_personality.h"

static const uint8_t s_ascii_to_hid[128][2] = { HID_ASCII_TO_KEYCODE };
static volatile uint8_t s_host_leds;

typedef struct {
    uint8_t matrix_key;
    uint8_t keycode;
    uint8_t mods;
    bool explicit_mods;   // true: `mods` replaces the held Shift state for this key
} active_key_t;

static active_key_t s_active[6];
static int s_n_active;
static uint8_t s_oneshot;     // pending one-shot modifiers
static bool s_shift, s_alt, s_space_down, s_space_used;
static char s_echo[29];

// ---------------------------------------------------------------------------
// TinyUSB HID callbacks
// ---------------------------------------------------------------------------
uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    return g_hid_keyboard_report_desc;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    if (report_type == HID_REPORT_TYPE_OUTPUT && bufsize >= 1) {
        s_host_leds = buffer[0];
    }
}

// ---------------------------------------------------------------------------
// Report handling
// ---------------------------------------------------------------------------
static void send_report(void)
{
    if (tud_suspended()) {
        tud_remote_wakeup();
    }
    if (!tud_mounted()) {
        return;
    }
    uint8_t keys[6] = {0};
    uint8_t mods = s_oneshot;
    uint8_t explicit_mods = 0;
    bool any_explicit = false;
    for (int i = 0; i < s_n_active; i++) {
        keys[i] = s_active[i].keycode;
        if (s_active[i].explicit_mods) {
            explicit_mods |= s_active[i].mods;
            any_explicit = true;
        }
    }
    mods |= any_explicit ? explicit_mods : (s_shift ? KEYBOARD_MODIFIER_LEFTSHIFT : 0);

    for (int i = 0; i < 50 && !tud_hid_ready(); i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    tud_hid_keyboard_report(0, mods, keys);
}

static void key_down(uint8_t matrix_key, uint8_t keycode, uint8_t mods, bool explicit_mods)
{
    if (s_n_active >= 6 || keycode == 0) {
        return;
    }
    s_active[s_n_active++] = (active_key_t){ matrix_key, keycode, mods, explicit_mods };
    send_report();
}

static void key_up(uint8_t matrix_key)
{
    bool found = false;
    for (int i = 0; i < s_n_active; i++) {
        if (s_active[i].matrix_key == matrix_key) {
            s_active[i] = s_active[--s_n_active];
            found = true;
            break;
        }
    }
    if (!found) {
        return;
    }
    if (s_n_active == 0) {
        s_oneshot = 0;   // one-shot modifiers apply to a single keystroke
    }
    send_report();
}

// Press-and-release for keys that have no physical "hold" (dial, space tap).
static void tap(uint8_t keycode, uint8_t mods, bool explicit_mods)
{
    key_down(0xFE, keycode, mods, explicit_mods);
    vTaskDelay(pdMS_TO_TICKS(10));
    key_up(0xFE);
}

// ---------------------------------------------------------------------------
// Screen
// ---------------------------------------------------------------------------
static void echo(const char *s)
{
    size_t cur = strlen(s_echo), add = strlen(s);
    size_t cap = sizeof(s_echo) - 1;
    if (add >= cap) {
        s = s + (add - cap);
        add = cap;
    }
    if (cur + add > cap) {
        memmove(s_echo, s_echo + (cur + add - cap), cap - add);
        cur = cap - add;
    }
    memcpy(s_echo + cur, s, add);
    s_echo[cur + add] = 0;
}

static void draw_status(bool full)
{
    if (full) {
        ui_header("USB Keyboard", NULL);
        ui_body_clear();
        ui_footer("Dial: arrows  Press: Enter  Hold: leave mode");
        int y = 128;
        const char *help[] = {
            "Space+key: 1-0 & symbols   Alt+q..h: #%&()[]{}\\<>^~`|",
            "Alt+z Esc  Alt+x Tab  Alt+m Del  Alt+n Ctrl+Alt+Del",
            "Alt+j/k Home/End   Alt+l / Alt+Enter: PgUp/PgDn",
            "Alt+c/v/b: next key gets Ctrl / Alt / Win(Cmd)",
            "Alt+Shift+q..p F1-F10, +a/s F11/F12  Alt+dial L/R",
        };
        for (int i = 0; i < 5; i++) {
            display_text(8, y + i * 14, help[i], COL_GREY, COL_BLACK, 1);
        }
    }
    bool mounted = usb_personality_mounted();
    int y = UI_BODY_Y + 2;
    display_fill(0, y, DISP_W, 20, COL_BLACK);
    display_text(14, y, mounted ? "Typing into computer" : "Plug into a computer", mounted ? COL_GREEN : COL_YELLOW,
                 COL_BLACK, 2);
    char mods[40];
    snprintf(mods, sizeof(mods), "%s%s%s%s%s", (s_host_leds & KEYBOARD_LED_CAPSLOCK) ? "CAPS " : "",
             (s_oneshot & KEYBOARD_MODIFIER_LEFTCTRL) ? "Ctrl+ " : "",
             (s_oneshot & KEYBOARD_MODIFIER_LEFTALT) ? "Alt+ " : "",
             (s_oneshot & KEYBOARD_MODIFIER_LEFTGUI) ? "Win+ " : "", s_alt ? "[ALT]" : "");
    y += 28;
    display_fill(0, y, DISP_W, 20, COL_BLACK);
    display_text(14, y, mods, COL_ACCENT, COL_BLACK, 2);
    y += 28;
    display_fill(8, y - 4, DISP_W - 16, 26, COL_DKGREY);
    display_text(14, y + 1, s_echo, COL_WHITE, COL_DKGREY, 2);
}

// ---------------------------------------------------------------------------
// Key translation
// ---------------------------------------------------------------------------
static const uint8_t s_fkeys_row0[10] = {
    HID_KEY_F1, HID_KEY_F2, HID_KEY_F3, HID_KEY_F4, HID_KEY_F5,
    HID_KEY_F6, HID_KEY_F7, HID_KEY_F8, HID_KEY_F9, HID_KEY_F10,
};

static void ascii_down(uint8_t matrix_key, char c)
{
    uint8_t shift = s_ascii_to_hid[(uint8_t)c][0] ? KEYBOARD_MODIFIER_LEFTSHIFT : 0;
    key_down(matrix_key, s_ascii_to_hid[(uint8_t)c][1], shift, true);
    char s[2] = { c, 0 };
    echo(s);
}

// Handles ALT-layer keys. Returns true if consumed.
static bool alt_layer_down(uint8_t k)
{
    if (s_shift) {
        if (k < 10) {
            key_down(k, s_fkeys_row0[k], 0, true);
            char s[6];
            snprintf(s, sizeof(s), "[F%d]", k + 1);
            echo(s);
            return true;
        }
        if (k == 10 || k == 11) {
            key_down(k, k == 10 ? HID_KEY_F11 : HID_KEY_F12, 0, true);
            echo(k == 10 ? "[F11]" : "[F12]");
            return true;
        }
    }
    switch (k) {
    case 21: key_down(k, HID_KEY_ESCAPE, 0, true); echo("[Esc]"); return true;          // z
    case 22: key_down(k, HID_KEY_TAB, 0, true); echo("[Tab]"); return true;             // x
    case 23: s_oneshot |= KEYBOARD_MODIFIER_LEFTCTRL; send_report(); return true;       // c
    case 24: s_oneshot |= KEYBOARD_MODIFIER_LEFTALT; send_report(); return true;        // v
    case 25: s_oneshot |= KEYBOARD_MODIFIER_LEFTGUI; send_report(); return true;        // b
    case 26:                                                                             // n
        key_down(k, HID_KEY_DELETE, KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_LEFTALT, true);
        echo("[CtrlAltDel]");
        return true;
    case 27:                                                                             // m
    case KEY_BACKSPACE: key_down(k, HID_KEY_DELETE, 0, true); echo("[Del]"); return true;
    case 16: key_down(k, HID_KEY_HOME, 0, true); echo("[Home]"); return true;           // j
    case 17: key_down(k, HID_KEY_END, 0, true); echo("[End]"); return true;             // k
    case 18: key_down(k, HID_KEY_PAGE_UP, 0, true); echo("[PgUp]"); return true;        // l
    case KEY_ENTER: key_down(k, HID_KEY_PAGE_DOWN, 0, true); echo("[PgDn]"); return true;
    default:
        break;
    }
    char c = kb_alt_char(k);
    if (c) {
        ascii_down(k, c);
        return true;
    }
    return false;
}

static void handle_key(uint8_t k, bool pressed)
{
    switch (k) {
    case KEY_CAPS:
        s_shift = pressed;
        send_report();
        return;
    case KEY_ALT:
        s_alt = pressed;
        return;
    case KEY_SPACE:
        if (pressed) {
            s_space_down = true;
            s_space_used = false;
        } else {
            s_space_down = false;
            if (!s_space_used) {
                tap(HID_KEY_SPACE, 0, false);
                echo(" ");
            }
        }
        return;
    default:
        break;
    }

    if (!pressed) {
        key_up(k);
        return;
    }

    if (s_alt && alt_layer_down(k)) {
        return;
    }
    if (s_space_down) {
        char c = kb_symbol_char(k);
        if (c) {
            s_space_used = true;
            ascii_down(k, c);
        }
        return;
    }
    if (k == KEY_ENTER) {
        key_down(k, HID_KEY_ENTER, 0, false);
        echo("[Ent]");
        return;
    }
    if (k == KEY_BACKSPACE) {
        key_down(k, HID_KEY_BACKSPACE, 0, false);
        size_t n = strlen(s_echo);
        if (n) {
            s_echo[n - 1] = 0;
        }
        return;
    }
    char c = kb_base_char(k);
    if (c) {
        key_down(k, s_ascii_to_hid[(uint8_t)c][1], 0, false);   // Shift comes from the held SHIFT key
        char s[2] = { s_shift ? (char)(c - 'a' + 'A') : c, 0 };
        echo(s);
    }
}

void mode_usb_keyboard_run(void)
{
    ESP_ERROR_CHECK(usb_personality_start(USB_PERSONALITY_HID_KBD));
    board_kb_backlight(40);

    draw_status(true);
    board_input_flush();
    uint8_t last_leds = 0xFF;
    bool last_mounted = false;
    while (true) {
        input_event_t ev;
        if (!board_input_get(&ev, pdMS_TO_TICKS(250))) {
            if (s_host_leds != last_leds || usb_personality_mounted() != last_mounted) {
                last_leds = s_host_leds;
                last_mounted = usb_personality_mounted();
                draw_status(false);
            }
            continue;
        }
        switch (ev.type) {
        case INPUT_KEY:
            handle_key(ev.key, ev.pressed);
            break;
        case INPUT_ROT_CW:
            tap(s_alt ? HID_KEY_ARROW_RIGHT : HID_KEY_ARROW_DOWN, 0, false);
            break;
        case INPUT_ROT_CCW:
            tap(s_alt ? HID_KEY_ARROW_LEFT : HID_KEY_ARROW_UP, 0, false);
            break;
        case INPUT_BTN_CLICK:
            tap(HID_KEY_ENTER, 0, false);
            echo("[Ent]");
            break;
        case INPUT_BTN_LONG:
            // Release everything first so nothing stays stuck down on the host.
            s_n_active = 0;
            s_oneshot = 0;
            s_shift = false;
            send_report();
            mode_leave_prompt("USB Keyboard");
            draw_status(true);
            continue;
        }
        draw_status(false);
    }
}
