// Swiss-Army-Knife firmware for the LilyGo T-LoRa Pager.
//
// Plug the pager into a computer over USB-C, pick a mode with the rotary dial, and
// the pager becomes that USB device:
//   - Wi-Fi Adapter : USB Ethernet (CDC-NCM) bridged to Wi-Fi
//   - BLE Adapter   : USB Bluetooth LE controller (HCI)
//   - USB Keyboard  : HID keyboard using the pager's QWERTY keys
//
// Until a mode is chosen the USB port stays in its ROM USB-Serial/JTAG state, so the
// board can always be re-flashed from the menu screen.

#include <stdio.h>
#include "board.h"
#include "display.h"
#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modes.h"
#include "settings.h"
#include "ui.h"

static const char *TAG = "main";

void mode_leave_prompt(const char *name)
{
    char q[64];
    snprintf(q, sizeof(q), "Leave %s?", name);
    if (ui_confirm("Switch mode", q, true)) {
        const char *lines[] = { "Returning to menu..." };
        ui_message("Swiss-Army-Knife", lines, 1, COL_ACCENT);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
}

static void splash(void)
{
    display_clear(COL_BLACK);
    // A tiny knife: red handle with a white cross.
    const int cx = DISP_W / 2, cy = 70;
    display_fill(cx - 36, cy - 22, 72, 44, COL_RED);
    display_fill(cx - 5, cy - 15, 10, 30, COL_WHITE);
    display_fill(cx - 15, cy - 5, 30, 10, COL_WHITE);
    display_text_centered(118, "Swiss-Army-Knife", COL_ACCENT, COL_BLACK, 3);
    display_text_centered(152, "LilyGo T-LoRa Pager", COL_WHITE, COL_BLACK, 2);
    char ver[48];
    snprintf(ver, sizeof(ver), "v%s", esp_app_get_description()->version);
    display_text_centered(186, ver, COL_GREY, COL_BLACK, 1);
    vTaskDelay(pdMS_TO_TICKS(1200));
}

// Power off: the charger disconnects the battery; the PWR button (1 s) turns it back on.
static void power_off(void)
{
    if (!ui_confirm("Power off", "Turn the pager off?", true)) {
        return;
    }
    // Only works on battery. Wait for USB-C to be unplugged (hold the dial to cancel).
    if (board_usb_power_present()) {
        const char *lines[] = { "Unplug USB-C to power off", "(it stays on while powered)", "",
                                "Hold the dial to cancel" };
        ui_message("Power off", lines, 4, COL_YELLOW);
        board_input_flush();
        while (board_usb_power_present()) {
            input_event_t ev;
            if (board_input_get(&ev, pdMS_TO_TICKS(250)) && ev.type == INPUT_BTN_LONG) {
                return;
            }
        }
    }
    const char *lines[] = { "Powering off", "", "Hold PWR for 1 s to turn on" };
    ui_message("Power off", lines, 3, COL_WHITE);
    vTaskDelay(pdMS_TO_TICKS(1200));
    display_backlight(false);
    board_power_off();
    // Still running: USB power came back, or the charger didn't respond.
    display_backlight(true);
    const char *fail[] = { "Couldn't power off", "Unplug USB-C and try again" };
    ui_message("Power off", fail, 2, COL_RED);
    vTaskDelay(pdMS_TO_TICKS(2500));
}

static void about(void)
{
    ui_header("About", NULL);
    ui_body_clear();
    ui_footer("Press or hold the dial to go back");
    const char *lines[] = {
        "Turn the dial to pick a mode, press to start it.",
        "Inside a mode, hold the dial to come back here.",
        "Wi-Fi Adapter: computer sees a USB Ethernet port.",
        "  Pick the Wi-Fi network on the pager itself.",
        "BLE Adapter: USB Bluetooth LE radio (Linux/Windows).",
        "USB Keyboard: type on any computer, even in BIOS.",
        "Wi-Fi Router: device gets 10.0.0.x, NAT to Wi-Fi,",
        "  and uses the pager's DNS (with your overrides).",
        "Kismet Sniffer: Wi-Fi + BLE capture over USB serial;",
        "  bridge apps are on the PAGER USB drive it shows.",
    };
    for (int i = 0; i < 11; i++) {
        display_text(12, UI_BODY_Y + i * 15, lines[i], i < 2 ? COL_ACCENT : COL_WHITE, COL_BLACK, 1);
    }
    board_input_flush();
    input_event_t ev;
    while (board_input_get(&ev, portMAX_DELAY)) {
        if (ev.type == INPUT_BTN_CLICK || ev.type == INPUT_BTN_LONG ||
            (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
            return;
        }
    }
}

// After an unexpected restart, say so: otherwise a crash just looks like "it rebooted".
static void report_last_reset(void)
{
    const char *why;
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC:    why = "Crash (panic)"; break;
    case ESP_RST_INT_WDT:  why = "Crash (interrupt watchdog)"; break;
    case ESP_RST_TASK_WDT: why = "Crash (task watchdog)"; break;
    case ESP_RST_WDT:      why = "Crash (watchdog)"; break;
    case ESP_RST_BROWNOUT: why = "Power dip (brownout): battery low?"; break;
    default: return;
    }
    bool dump = esp_core_dump_image_check() == ESP_OK;
    ESP_LOGW(TAG, "last reset: %s%s", why, dump ? ", core dump saved" : "");
    const char *lines[] = { "The pager restarted unexpectedly:", why,
                            dump ? "A crash report was saved in flash." : "",
                            "Press the dial to continue" };
    ui_message("Swiss-Army-Knife", lines, 4, COL_RED);
    ui_footer(NULL);
    input_event_t ev;
    board_input_flush();
    while (board_input_get(&ev, pdMS_TO_TICKS(15000))) {
        if (ev.type == INPUT_BTN_CLICK || ev.type == INPUT_BTN_LONG ||
            (ev.type == INPUT_KEY && ev.pressed && ev.key == KEY_ENTER)) {
            break;
        }
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(settings_init());
    ESP_ERROR_CHECK(board_init());
    ESP_ERROR_CHECK(display_init());
    splash();
    report_last_reset();

    static const char *const items[] = {
        [MODE_WIFI_ADAPTER] = "Wi-Fi Adapter",
        [MODE_BLE_ADAPTER] = "BLE Adapter",
        [MODE_USB_KEYBOARD] = "USB Keyboard",
        [MODE_WIFI_ROUTER] = "Wi-Fi Router (NAT + DNS)",
        [MODE_SNIFFER] = "Kismet Sniffer",
        [MODE_COUNT] = "About",
        [MODE_COUNT + 1] = "Power off",
    };
    int sel = settings_get_last_mode();
    if (sel < 0 || sel >= MODE_COUNT) {
        sel = MODE_WIFI_ADAPTER;
    }

    while (true) {
        int choice = ui_menu("Swiss-Army-Knife", items, MODE_COUNT + 2, sel,
                             "Turn: choose mode   Press: start");
        if (choice < 0) {
            continue;   // nothing to go back to from the top menu
        }
        sel = choice;
        if (choice == MODE_COUNT) {
            about();
            continue;
        }
        if (choice == MODE_COUNT + 1) {
            power_off();
            continue;
        }
        settings_set_last_mode(choice);
        ESP_LOGI(TAG, "Starting mode %d", choice);
        switch ((app_mode_t)choice) {
        case MODE_WIFI_ADAPTER:
            mode_wifi_adapter_run();
            break;
        case MODE_BLE_ADAPTER:
            mode_ble_adapter_run();
            break;
        case MODE_USB_KEYBOARD:
            mode_usb_keyboard_run();
            break;
        case MODE_WIFI_ROUTER:
            mode_wifi_router_run();
            break;
        case MODE_SNIFFER:
            mode_sniffer_run();
            break;
        default:
            break;
        }
    }
}
